#include "abi_bridge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>
#include "guest_function_imports.h"
#include "guest_small_data.h"
#include "hle_stubs.h"
#include "runtime_log.h"

// Nothing reads CpuContext by offset; these asserts just canary accidental field reordering
// (the order is a cache-locality choice explained at the struct definition).
static_assert(offsetof(CpuContext, gpr) == 0);
static_assert(offsetof(CpuContext, cr) == 128);
static_assert(offsetof(CpuContext, lr) == 132);
static_assert(offsetof(CpuContext, ctr) == 136);
static_assert(offsetof(CpuContext, xer) == 140);
static_assert(offsetof(CpuContext, fpscr) == 144);
static_assert(offsetof(CpuContext, pc) == 148);
static_assert(offsetof(CpuContext, fpr) == 152);
static_assert(offsetof(CpuContext, gqr) == 408);
static_assert(offsetof(CpuContext, hid0) == 440);
static_assert(offsetof(CpuContext, hid1) == 444);
static_assert(offsetof(CpuContext, hid2) == 448);
static_assert(offsetof(CpuContext, srr0) == 452);
static_assert(offsetof(CpuContext, srr1) == 456);
static_assert(offsetof(CpuContext, msr) == 460);
static_assert(sizeof(CpuContext) == 464);

namespace {
std::vector<TranslatedFunctionInfo>& Registry() {
    static std::vector<TranslatedFunctionInfo> entries;
    return entries;
}

size_t& PriorityOverrideCount() {
    static size_t count = 0;
    return count;
}

std::mutex& RegistryMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<uint32_t, size_t>& AddressIndex() {
    static std::unordered_map<uint32_t, size_t> index;
    return index;
}

std::vector<RawDispatchRecord>& DynamicRawDispatchEntries() {
    static std::vector<RawDispatchRecord> entries;
    return entries;
}

const StaticIndirectDispatchTable*& GeneratedIndirectDispatchTable() {
    static const StaticIndirectDispatchTable* table = nullptr;
    return table;
}

std::unordered_map<uint32_t, std::vector<size_t>>& AddressEntries() {
    static std::unordered_map<uint32_t, std::vector<size_t>> entries;
    return entries;
}

struct HostEntryRef {
    uintptr_t addr = 0;
    size_t index = 0;
};

std::vector<HostEntryRef>& HostIndex() {
    static std::vector<HostEntryRef> index;
    return index;
}

std::atomic_bool& RegistryFrozen() {
    static std::atomic_bool frozen{false};
    return frozen;
}

const char* KindLabel(FunctionKind kind) {
    switch (kind) {
    case FunctionKind::BaseTranslated:
        return "base translated";
    case FunctionKind::ModTranslated:
        return "mod translated";
    case FunctionKind::Native:
        return "native";
    }
    return "unknown";
}

uint32_t DefaultPriorityForKind(FunctionKind kind) {
    switch (kind) {
    case FunctionKind::BaseTranslated:
        return kBaseTranslatedFunctionPriority;
    case FunctionKind::ModTranslated:
        return kModTranslatedFunctionPriorityBase;
    case FunctionKind::Native:
        return kNativeFunctionPriority;
    }
    return 0;
}

uint32_t EffectivePriority(const TranslatedFunctionInfo& info) {
    return info.priority != 0 ? info.priority : DefaultPriorityForKind(info.kind);
}

uint32_t KindTieBreaker(FunctionKind kind) {
    switch (kind) {
    case FunctionKind::BaseTranslated:
        return 0;
    case FunctionKind::ModTranslated:
        return 1;
    case FunctionKind::Native:
        return 2;
    }
    return 0;
}

bool IsBetterCandidate(const TranslatedFunctionInfo& candidate, const TranslatedFunctionInfo& current) {
    const uint32_t candidatePriority = EffectivePriority(candidate);
    const uint32_t currentPriority = EffectivePriority(current);
    if (candidatePriority != currentPriority) {
        return candidatePriority > currentPriority;
    }

    const uint32_t candidateKindRank = KindTieBreaker(candidate.kind);
    const uint32_t currentKindRank = KindTieBreaker(current.kind);
    if (candidateKindRank != currentKindRank) {
        return candidateKindRank > currentKindRank;
    }

    return candidate.moduleId > current.moduleId;
}

bool IsSameRegistration(const TranslatedFunctionInfo& a, const TranslatedFunctionInfo& b) {
    return a.address == b.address &&
           a.kind == b.kind &&
           EffectivePriority(a) == EffectivePriority(b) &&
           a.moduleId == b.moduleId;
}

void RebuildIndicesLocked() {
    auto& entries = Registry();
    auto& addrIndex = AddressIndex();
    auto& addressEntries = AddressEntries();
    auto& rawDispatchEntries = DynamicRawDispatchEntries();
    auto& hostIndex = HostIndex();

    addrIndex.clear();
    addressEntries.clear();
    rawDispatchEntries.clear();
    hostIndex.clear();
    addrIndex.reserve(entries.size());
    addressEntries.reserve(entries.size());

    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        addressEntries[entry.address].push_back(i);
        auto addressIt = addrIndex.find(entry.address);
        if (addressIt == addrIndex.end() || IsBetterCandidate(entry, entries[addressIt->second])) {
            addrIndex[entry.address] = i;
        }
        if (entry.entryPoint) {
            hostIndex.push_back({reinterpret_cast<uintptr_t>(entry.entryPoint), i});
        }
    }

    std::sort(hostIndex.begin(), hostIndex.end(), [](const HostEntryRef& a, const HostEntryRef& b) {
        return a.addr < b.addr;
    });

    const bool translatedWinnersAreGenerated = GeneratedIndirectDispatchTable() != nullptr;
    rawDispatchEntries.reserve(translatedWinnersAreGenerated ? 256u : addrIndex.size());
    for (const auto& [address, index] : addrIndex) {
        const auto& entry = entries[index];
        if (!entry.rawCpuInvoker || !entry.mustRemainDynamicallyDispatchable) {
            continue;
        }
        if (translatedWinnersAreGenerated && entry.kind != FunctionKind::Native) {
            continue;
        }
        rawDispatchEntries.push_back(RawDispatchRecord{
            .address = address,
            .entry = entry.rawCpuInvoker,
            .nonvolatileFprWriteMask = NonvolatileFprGuardMaskFor(&entry),
            .preserveNonvolatileGprs = ShouldPreserveNonvolatileGprsForRawCpuCall(&entry),
        });
    }
    std::sort(rawDispatchEntries.begin(), rawDispatchEntries.end(),
              [](const RawDispatchRecord& a, const RawDispatchRecord& b) {
                  return a.address < b.address;
              });
}

std::string ValidateGeneratedIndirectDispatchLocked() {
    const auto* table = GeneratedIndirectDispatchTable();
    if (!table) {
        return {};
    }
    if (!table->profileName || !table->segments || !table->entries || table->entryCount == 0) {
        return "Invalid generated indirect dispatch table";
    }

    uint32_t previousAddress = 0;
    for (size_t i = 0; i < table->entryCount; ++i) {
        const auto& record = table->entries[i];
        if ((record.address & 3u) != 0 || !record.entry ||
            (i != 0 && record.address <= previousAddress) ||
            FindStaticIndirectDispatchEntry(table, record.address) != &record) {
            std::ostringstream message;
            message << "Malformed generated indirect dispatch entry " << i
                    << " for profile '" << table->profileName << "'";
            return message.str();
        }
        previousAddress = record.address;

        const auto winner = AddressIndex().find(record.address);
        if (winner == AddressIndex().end()) {
            std::ostringstream message;
            message << "Generated indirect dispatch target 0x" << std::hex << record.address
                    << " is not registered for profile '" << table->profileName << "'";
            return message.str();
        }
        const auto* info = &Registry()[winner->second];
        if (info->kind == FunctionKind::Native) {
            // A native wrapper (REGISTER_NATIVE_WRAPPER_AS) wins the address but keeps its base translation in
            // the generated table; BuildRawDispatchTableLocked puts the native record first. Validate the
            // table record against that base translation instead.
            const TranslatedFunctionInfo* base = nullptr;
            for (const auto& entry : Registry()) {
                if (entry.address == record.address && entry.kind != FunctionKind::Native &&
                    entry.rawCpuInvoker == record.entry) {
                    base = &entry;
                    break;
                }
            }
            if (base != nullptr) {
                info = base;
            }
        }
        if (info->kind == FunctionKind::Native || info->rawCpuInvoker != record.entry ||
            NonvolatileFprGuardMaskFor(info) != record.nonvolatileFprWriteMask ||
            record.preserveNonvolatileGprs) {
            std::ostringstream message;
            message << "Stale generated indirect dispatch winner at 0x" << std::hex
                    << record.address << " for profile '" << table->profileName << "'";
            return message.str();
        }
    }

    for (const auto& [address, index] : AddressIndex()) {
        const auto& info = Registry()[index];
        if ((info.kind == FunctionKind::BaseTranslated || info.kind == FunctionKind::ModTranslated) &&
            info.rawCpuInvoker && !FindStaticIndirectDispatchEntry(table, address)) {
            std::ostringstream message;
            message << "Generated indirect dispatch profile '" << table->profileName
                    << "' omits translated winner 0x" << std::hex << address;
            return message.str();
        }
    }
    return {};
}
}

uint32_t FilterScnRendererPathMaskOption(uint32_t pathMask) noexcept {
    return RuntimeGameGraphicsOptions::FilterScnRendererPathMask(pathMask);
}

void ReportMissingIndirectJumpTarget(uint32_t target, CpuContext* cpu) {
    // If not registered, this is likely a switch table jump to an intra-function label.
    // The translator should have recognized this pattern and generated proper switch code.
    RT_LOG(RT_TAG_RUNTIME) << "InvokeIndirectJump: target 0x"
              << std::hex << target << std::dec
              << " is not a registered function.\n"
              << "This is likely a switch statement jump table that the translator\n"
              << "failed to recognize. The function containing this bctr needs\n"
              << "proper switch pattern recognition." << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Indirect jump context: pc=0x" << std::hex << cpu->pc
              << " lr=0x" << cpu->lr << " ctr=0x" << cpu->ctr
              << " r1=0x" << cpu->gpr[1] << " r3=0x" << cpu->gpr[3]
              << " r29=0x" << cpu->gpr[29] << " r30=0x" << cpu->gpr[30]
              << " r31=0x" << cpu->gpr[31] << std::dec << std::endl;
    DumpHostStackTraceForRuntimeHelper();
    std::fflush(stderr);
    std::ostringstream message;
    message << "The game stopped because an indirect jump targeted guest address 0x"
            << std::hex << target
            << ", but that address is not a registered translated function.\n\n"
            << "The translator may have missed a switch/jump-table target.";
    // Same artifact set as RuntimeCrash::FatalMissingGuestTarget, which is this
    // path's sibling for indirect *calls*: MarkFatalErrorReported below stops the
    // atexit reporter, so the crash log has to be written here.
    RuntimeCrash::WriteCrashArtifacts("missing_jump_target", message.str(), &target);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup("Missing indirect jump target", message.str());
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

void RegisterStaticIndirectDispatchTable(const StaticIndirectDispatchTable* table) {
    std::lock_guard<std::mutex> lock(RegistryMutex());
    if (RegistryFrozen().load(std::memory_order_acquire)) {
        RT_LOG(RT_TAG_RUNTIME) << "ERROR: Generated indirect dispatch table registered after finalization" << std::endl;
        ShowRuntimeFatalPopup("translated dispatch initialization failed",
                              "A generated indirect-dispatch table was registered after the function registry was finalized.");
        std::abort();
    }
    auto*& registered = GeneratedIndirectDispatchTable();
    if (registered && registered != table) {
        RT_LOG(RT_TAG_RUNTIME) << "ERROR: Multiple generated indirect dispatch profiles were linked" << std::endl;
        ShowRuntimeFatalPopup("translated dispatch initialization failed",
                              "Multiple generated indirect-dispatch profiles were linked into the same product.");
        std::abort();
    }
    registered = table;
}

void RegisterBulkTranslatedFunctions(const BulkTranslatedFunctionRecord* records, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const auto& record = records[i];
        TranslatedFunctionInfo info;
        info.address = record.address;
        info.name = record.name ? record.name : "";
        info.moduleId = record.moduleId;
        info.priority = record.priority;
        info.nonvolatileFprWriteMask = record.preservesNonvolatileFprs
            ? 0u
            : (record.nonvolatileFprWriteMask & kPpcAllNonvolatileFprMask);
        info.entryPoint = reinterpret_cast<void*>(record.entry);
        info.rawCpuInvoker = record.entry;
        info.mustRemainDynamicallyDispatchable = record.mustRemainDynamicallyDispatchable;
        info.kind = record.kind;
        TranslatedFunctionRegistry::Register(std::move(info));
    }
}

void TranslatedFunctionRegistry::Register(TranslatedFunctionInfo info) {
    std::lock_guard<std::mutex> lock(RegistryMutex());
    if (RegistryFrozen().load(std::memory_order_acquire)) {
        RT_LOG(RT_TAG_RUNTIME) << "ERROR: Attempted to register function after registry was finalized: 0x"
                  << std::hex << info.address << " '" << info.name << "'" << std::dec << std::endl;
        ShowRuntimeFatalPopup("translated function registration failed",
                              "A translated function was registered after guest execution had already been finalized.");
        std::abort();
    }
    info.priority = EffectivePriority(info);

    auto& entries = Registry();
    auto& addrIndex = AddressIndex();
    auto& addressEntries = AddressEntries();

    auto sameAddressIt = addressEntries.find(info.address);
    if (sameAddressIt != addressEntries.end()) {
        for (const size_t existingIndex : sameAddressIt->second) {
            const auto& existing = entries[existingIndex];
            if (IsSameRegistration(existing, info)) {
                RT_LOG(RT_TAG_RUNTIME) << "Duplicate " << KindLabel(info.kind) << " registration for " << info.name << " (0x"
                          << std::hex << info.address << ") ignored" << std::dec << std::endl;
                return;
            }
        }
    }

    entries.push_back(std::move(info));
    const size_t index = entries.size() - 1;
    addressEntries[entries[index].address].push_back(index);
    auto bestAddressIt = addrIndex.find(entries[index].address);
    if (bestAddressIt == addrIndex.end() || IsBetterCandidate(entries[index], entries[bestAddressIt->second])) {
        if (bestAddressIt != addrIndex.end()) {
            // Expected on every mod entry - a Retro Rewind boot has thousands.
            // Counted here and reported once by Finalize instead of per address.
            ++PriorityOverrideCount();
        }
        addrIndex[entries[index].address] = index;
    }
    if (entries[index].entryPoint) {
        HostIndex().push_back({reinterpret_cast<uintptr_t>(entries[index].entryPoint), index});
    }
}

void TranslatedFunctionRegistry::Finalize() {
    if (const size_t overrides = PriorityOverrideCount(); overrides != 0) {
        RT_LOG(RT_TAG_RUNTIME) << overrides
                  << " registration(s) took over an address by priority" << std::endl;
    }
    std::string validationError;
    {
        std::lock_guard<std::mutex> lock(RegistryMutex());
        // Publication is one-way: cached pointers into the rebuilt vectors
        // remain valid for the lifetime of the process.
        if (RegistryFrozen().load(std::memory_order_acquire)) {
            return;
        }
        RebuildIndicesLocked();
        validationError = ValidateGeneratedIndirectDispatchLocked();
        if (validationError.empty()) {
            // Duplicate-registration tracking is initialization-only. AddressIndex
            // owns every published winner after this point, and Register rejects
            // later writes, so release the per-address candidate vectors before
            // the game starts.
            auto& addressEntries = AddressEntries();
            addressEntries.clear();
            addressEntries.rehash(0);
            BuildRawDispatchTableLocked();
            RegistryFrozen().store(true, std::memory_order_release);
            lookupPublished_.store(true, std::memory_order_release);
        }
    }
    if (!validationError.empty()) {
        throw std::runtime_error("[" RT_TAG_RUNTIME "] " + validationError);
    }
}

const TranslatedFunctionInfo* TranslatedFunctionRegistry::FindByAddressPtrSlow(uint32_t address) {
    if (RegistryFrozen().load(std::memory_order_acquire)) {
        const auto it = AddressIndex().find(address);
        return it != AddressIndex().end() ? &Registry()[it->second] : nullptr;
    }

    std::lock_guard<std::mutex> lock(RegistryMutex());
    auto it = AddressIndex().find(address);
    if (it != AddressIndex().end()) {
        return &Registry()[it->second];
    }
    for (auto& entry : Registry()) {
        if (entry.address == address) {
            return &entry;
        }
    }
    return nullptr;
}

namespace {

[[noreturn]] void ReportMissingGuestFunction(uint32_t address) {
    RT_LOG(RT_TAG_RUNTIME) << "ERROR: no translation registered at 0x" << std::hex << address << std::dec
                           << std::endl;
    std::ostringstream message;
    message << "The runtime calls the translated function at guest address 0x" << std::hex << address
            << ", but it was not translated.";
    RuntimeCrash::WriteCrashArtifacts("missing_guest_function", message.str(), &address);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup("Missing translated function", message.str());
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

} // namespace

GuestFunctions::Entry GuestFunctions::BaseTranslation(uint32_t address) {
    {
        std::unique_lock<std::mutex> lock(RegistryMutex(), std::defer_lock);
        if (!RegistryFrozen().load(std::memory_order_acquire)) {
            lock.lock();
        }
        for (const auto& entry : Registry()) {
            if (entry.address == address && entry.kind == FunctionKind::BaseTranslated && entry.rawCpuInvoker) {
                return entry.rawCpuInvoker;
            }
        }
    }
    ReportMissingGuestFunction(address);
}

GuestFunctions::Entry GuestFunctions::NextTranslation(uint32_t address) {
    {
        std::unique_lock<std::mutex> lock(RegistryMutex(), std::defer_lock);
        if (!RegistryFrozen().load(std::memory_order_acquire)) {
            lock.lock();
        }
        const TranslatedFunctionInfo* best = nullptr;
        for (const auto& entry : Registry()) {
            if (entry.address == address && entry.kind != FunctionKind::Native && entry.rawCpuInvoker &&
                (!best || IsBetterCandidate(entry, *best))) {
                best = &entry;
            }
        }
        if (best) {
            return best->rawCpuInvoker;
        }
    }
    ReportMissingGuestFunction(address);
}

void TranslatedFunctionRegistry::BuildRawDispatchTableLocked() {
    const auto* generated = GeneratedIndirectDispatchTable();
    const auto& dynamic = DynamicRawDispatchEntries();
    const size_t generatedCount = generated != nullptr ? generated->entryCount : 0;
    uint32_t bits = 10;
    while ((size_t{1} << bits) < (generatedCount + dynamic.size()) * 2) {
        ++bits;
    }
    static std::vector<RawDispatchHashSlot> slots;
    static RawDispatchHashTable table;
    slots.assign(size_t{1} << bits, RawDispatchHashSlot{0, nullptr});
    table = {slots.data(), (1u << bits) - 1u, 32u - bits};
    // The first record put at an address wins. With a generated table the dynamic records are only the native
    // winners; a native wrapper (REGISTER_NATIVE_WRAPPER_AS) keeps its base translation in the generated table,
    // so the dynamic records go first or indirect jumps and tail calls would bypass the wrapper.
    const auto put = [](const RawDispatchRecord& record) {
        for (uint32_t index = RawDispatchHashIndex(table, record.address);; index = (index + 1) & table.mask) {
            RawDispatchHashSlot& slot = slots[index];
            if (slot.record == nullptr) {
                slot = {record.address, &record};
                return;
            }
            if (slot.address == record.address) {
                return;
            }
        }
    };
    for (const auto& record : dynamic) {
        put(record);
    }
    for (size_t i = 0; i < generatedCount; ++i) {
        put(generated->entries[i]);
    }
    rawDispatchTable_.store(&table, std::memory_order_release);
}

std::optional<TranslatedFunctionInfo> FindTranslatedFunctionByHostAddress(uintptr_t hostAddr) {
    const bool frozen = RegistryFrozen().load(std::memory_order_acquire);
    if (!frozen) {
        std::lock_guard<std::mutex> lock(RegistryMutex());
        RebuildIndicesLocked();
    }

    const auto& entries = Registry();
    const auto& sorted = HostIndex();
    if (sorted.empty()) {
        return std::nullopt;
    }

    auto it = std::upper_bound(sorted.begin(), sorted.end(), hostAddr,
                               [](uintptr_t addr, const HostEntryRef& ref) { return addr < ref.addr; });

    if (it == sorted.begin()) {
        return std::nullopt;
    }
    --it;

    uintptr_t funcStart = it->addr;
    uintptr_t funcEnd;
    auto nextIt = it + 1;
    if (nextIt != sorted.end()) {
        funcEnd = nextIt->addr;
    } else {
        funcEnd = funcStart + 256 * 1024;
    }

    if (hostAddr >= funcStart && hostAddr < funcEnd) {
        return entries[it->index];
    }
    return std::nullopt;
}

std::optional<TranslatedFunctionInfo> FindNearestTranslatedFunction(uint32_t address) {
    std::optional<TranslatedFunctionInfo> best;
    uint32_t bestDelta = UINT32_MAX;
    const auto scan = [&] {
        for (const auto& info : Registry()) {
            if (address < info.address) {
                continue;
            }
            const uint32_t delta = address - info.address;
            if (delta < bestDelta) {
                bestDelta = delta;
                best = info;
            }
        }
    };
    if (RegistryFrozen().load(std::memory_order_acquire)) {
        scan();
    } else {
        std::lock_guard<std::mutex> lock(RegistryMutex());
        scan();
    }
    return best;
}

namespace {
CpuContext g_persistentCpu{};
}

CpuContext& GetPersistentCpuContext() {
    return g_persistentCpu;
}

void InitializePersistentCpuContext() {
    // Idempotent by contract: generated mod code calls this again before each of
    // its initializers, after the boot path has already established r1 and live
    // guest state in the persistent context. Never clear the context here; only
    // seed the PowerPC ABI environmental registers if no one has yet:
    // r2 = _SDA2_BASE_ (read-only small data), r13 = _SDA_BASE_.
    if (g_persistentCpu.gpr[2] == 0) {
        g_persistentCpu.gpr[2] = GuestSmallData::kSda2Base;
    }
    if (g_persistentCpu.gpr[13] == 0) {
        g_persistentCpu.gpr[13] = GuestSmallData::kSda1Base;
    }
}

[[noreturn]] void PPC_Undefined(uint32_t pc, uint32_t rawInstruction, const char* details)
{
    std::fprintf(stderr,
                 "[runtime] UNDEFINED guest instruction: pc=0x%08X raw=0x%08X %s\n",
                 pc,
                 rawInstruction,
                 details ? details : "");
    char message[256]{};
    std::snprintf(message, sizeof(message),
                  "The game stopped because it reached an unsupported guest instruction at PC 0x%08X (instruction 0x%08X).\n\n%s",
                  pc, rawInstruction, details ? details : "No additional details were provided.");
    ShowRuntimeFatalPopup("Unsupported guest instruction", message);
    std::abort();
}

// ---------------------------------------------------------------------------
// Call tracing (debug): SIN_CALLTRACE=1 writes calltrace.txt with every guest
// call target the first time it is called, in execution order. Shows exactly
// where a stalled boot stops making progress.
namespace CallTrace {
bool g_enabled = [] {
    const char* v = std::getenv("SIN_CALLTRACE");
    return v && *v && *v != '0';
}();

// SIN_CALLPROF=1: count every guest call that passes the dispatch hook and print the 40 hottest
// targets to stderr every 10 s ("[prof] addr count"), then reset. Shows what runs per frame.
static std::atomic<uint32_t>* ProfCounts() {
    static std::atomic<uint32_t>* counts = [] {
        auto* p = static_cast<std::atomic<uint32_t>*>(std::calloc(0x01800000u / 4, sizeof(uint32_t)));
        return p;
    }();
    return counts;
}

static bool ProfEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("SIN_CALLPROF");
        if (!(v && *v && *v != '0')) return false;
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                std::vector<std::pair<uint32_t, uint32_t>> rows;
                std::atomic<uint32_t>* c = ProfCounts();
                for (uint32_t i = 0; i < 0x01800000u / 4; ++i) {
                    const uint32_t n = c[i].exchange(0, std::memory_order_relaxed);
                    if (n) rows.emplace_back(n, 0x80000000u + i * 4);
                }
                std::sort(rows.rbegin(), rows.rend());
                std::fprintf(stderr, "[prof] ---- %zu distinct targets in the last 10 s\n", rows.size());
                for (size_t r = 0; r < rows.size() && r < 25; ++r) {
                    std::fprintf(stderr, "[prof] %08X %u\n", rows[r].second, rows[r].first);
                }
                size_t shown = 0;
                for (size_t r = 0; r < rows.size() && shown < 60; ++r) {
                    const uint32_t a = rows[r].second;
                    if (a < 0x80150000u || a >= 0x801F0000u) {
                        std::fprintf(stderr, "[prof-game] %08X %u\n", a, rows[r].first);
                        ++shown;
                    }
                }
                std::fflush(stderr);
            }
        }).detach();
        return true;
    }();
    return on;
}

static const bool g_profInit = ProfEnabled();

void Record(uint32_t target) {
    constexpr uint32_t kBase = 0x80000000u;
    constexpr uint32_t kSpan = 0x01800000u;
    if (g_profInit && target >= kBase && target < kBase + kSpan) {
        ProfCounts()[(target - kBase) >> 2].fetch_add(1, std::memory_order_relaxed);
    }
    static std::atomic<uint64_t> seen[(kSpan / 4 + 63) / 64];
    static std::atomic<uint32_t> counter{0};
    static std::mutex fileMutex;
    static FILE* file = nullptr;
    if (target < kBase || target >= kBase + kSpan) {
        return;
    }
    const uint32_t idx = (target - kBase) >> 2;
    const uint64_t bit = 1ull << (idx & 63);
    if (seen[idx >> 6].fetch_or(bit, std::memory_order_relaxed) & bit) {
        return;
    }
    std::lock_guard<std::mutex> lock(fileMutex);
    if (!file) {
        file = std::fopen("calltrace.txt", "w");
        if (!file) {
            g_enabled = false;
            return;
        }
    }
    std::fprintf(file, "%u %08X\n", counter.fetch_add(1) + 1, target);
    std::fflush(file);
}

static std::vector<uint32_t>& WatchedTargets() {
    static std::vector<uint32_t> targets = [] {
        std::vector<uint32_t> out;
        if (const char* v = std::getenv("SIN_TRACE_ARGS")) {
            const char* p = v;
            while (*p) {
                char* end = nullptr;
                const unsigned long value = std::strtoul(p, &end, 16);
                if (end == p) { ++p; continue; }
                out.push_back(static_cast<uint32_t>(value));
                p = end;
            }
        }
        return out;
    }();
    return targets;
}

bool g_argsEnabled = !WatchedTargets().empty();

// SIN_CALLRING=1: keep a small ring of recent bridged guest calls and print a
// compressed view every five seconds. Unlike the first-seen calltrace this
// shows the loop a stalled boot is actually repeating.
bool g_ringEnabled = [] {
    const char* v = std::getenv("SIN_CALLRING");
    return v && *v && *v != '0';
}();

// Same translation unit and after the three flags, so ordered dynamic initialization sees them set.
bool g_anyEnabled = g_enabled || g_argsEnabled || g_ringEnabled;

// Keeps the original order: ring, first-seen trace, then argument logging.
void RecordEnabled(uint32_t target, const CpuContext* ctx) {
    if (g_ringEnabled) {
        RecordRing(target, ctx);
    }
    if (g_enabled) {
        Record(target);
    }
    if (g_argsEnabled) {
        RecordArgs(target, ctx);
    }
}

void RecordRing(uint32_t target, const CpuContext* ctx) {
    struct Entry { uint32_t target; uint32_t lr; };
    constexpr size_t kSize = 4096;
    static Entry entries[kSize];
    static std::atomic<uint32_t> cursor{0};
    static std::atomic<bool> printerStarted{false};
    const uint32_t index = cursor.fetch_add(1, std::memory_order_relaxed);
    entries[index % kSize] = {target, ctx ? ctx->lr : 0};
    if (!printerStarted.exchange(true)) {
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                const uint32_t end = cursor.load(std::memory_order_relaxed);
                const uint32_t count = std::min<uint32_t>(end, kSize);
                std::map<uint32_t, uint32_t> counts;
                for (uint32_t i = 0; i < count; ++i) {
                    ++counts[entries[(end - count + i) % kSize].target];
                }
                std::vector<std::pair<uint32_t, uint32_t>> rows;
                for (const auto& [target, n] : counts) rows.emplace_back(n, target);
                std::sort(rows.rbegin(), rows.rend());
                std::fprintf(stderr, "[ring] calls=%u distinct=%zu hot:", end, rows.size());
                for (size_t i = 0; i < rows.size() && i < 18; ++i) {
                    std::fprintf(stderr, " %08Xx%u", rows[i].second, rows[i].first);
                }
                std::fprintf(stderr, "\n[ring] tail:");
                uint32_t previous = 0, repeat = 0;
                auto flush = [&] {
                    if (repeat) std::fprintf(stderr, " %08Xx%u", previous, repeat);
                    repeat = 0;
                };
                const uint32_t tail = std::min<uint32_t>(count, 96);
                for (uint32_t i = 0; i < tail; ++i) {
                    const uint32_t target = entries[(end - tail + i) % kSize].target;
                    if (target == previous) {
                        ++repeat;
                    } else {
                        flush();
                        previous = target;
                        repeat = 1;
                    }
                }
                flush();
                std::fprintf(stderr, "\n");
                std::fflush(stderr);
            }
        }).detach();
    }
}

extern "C" void SinDebugSnapshot(const char* why);

void RecordArgs(uint32_t target, const CpuContext* ctx) {
    static const uint32_t dumpOn = [] {
        const char* v = std::getenv("SIN_DUMP_ON");
        return v && *v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 16)) : 0u;
    }();
    static std::atomic<bool> dumped{false};
    if (dumpOn != 0 && target == dumpOn && !dumped.exchange(true)) {
        std::fprintf(stderr, "[trace] SIN_DUMP_ON %08X r3=%08X r4=%08X r5=%08X: writing snapshot\n", target,
                     ctx->gpr[3], ctx->gpr[4], ctx->gpr[5]);
        SinDebugSnapshot("dump_on");
    }
    static std::atomic<int> hits[64];
    const auto& watched = WatchedTargets();
    for (size_t i = 0; i < watched.size() && i < 64; ++i) {
        if (watched[i] == target && hits[i].fetch_add(1) < 200) {
            std::fprintf(stderr, "[trace] %08X r3=%08X r4=%08X r5=%08X r6=%08X lr=%08X\n", target,
                         ctx->gpr[3], ctx->gpr[4], ctx->gpr[5], ctx->gpr[6], ctx->lr);
        }
    }
}
} // namespace CallTrace

// ---------------------------------------------------------------------------
// Periodic alarm service from the guest-call path (see dispatch.h). The
// deferred variant runs alarm handlers on a private copy of the current
// register file - interrupt semantics - and keeps guest thread switches
// deferred, so it is safe to call mid-translation.
// ---------------------------------------------------------------------------
namespace PeriodicAlarmService {

int64_t ServiceIntervalUs() {
    static const int64_t interval = [] {
        // Tunable for diagnosis; 1 ms keeps ~2 ms BTE ticks within jitter.
        const char* v = std::getenv("SIN_ALARM_PUMP_US");
        const int64_t parsed = v ? std::atoll(v) : 0;
        return parsed > 0 ? parsed : 1000;
    }();
    return interval;
}

void MaybeServiceAlarms(CpuContext* ctx) {
    (void)ctx;
    using namespace std::chrono;
    static std::atomic<int64_t> s_nextDueUs{0};
    const int64_t nowUs = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    if (nowUs < s_nextDueUs.load(std::memory_order_relaxed)) {
        return;
    }
    // Publish the next deadline before servicing so re-entrant calls made by
    // the alarm handlers themselves do not stampede the pump.
    s_nextDueUs.store(nowUs + ServiceIntervalUs(), std::memory_order_relaxed);
    OS_HLE_ProcessAlarmsDeferred(8);
}

} // namespace PeriodicAlarmService
