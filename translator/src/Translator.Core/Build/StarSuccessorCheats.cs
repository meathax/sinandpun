namespace Translator.Core.Build;

// R2VE01 cheats: the Gecko codes Dolphin downloads for this game (codes.rc24.xyz, R2VE01).
// A static recompilation cannot patch code bytes at run time, so every guest instruction a
// Gecko code rewrites is lowered to a runtime-gated variant (runtime/include/sin_cheats.h).
// Leaf functions are also patched where the translator inlined them. Generation fails if the
// audited translated shape changes, instead of silently dropping a cheat.
internal static class StarSuccessorCheats
{
    private const string Include = "#include \"sin_cheats.h\"\n";

    // Non-leaf functions: each edit must match exactly once.
    private static readonly Dictionary<uint, (string From, string To)[]> Sites = new()
    {
        // Infinite HP [ZiT]/[Skiller], C2 at 800F6A00: the HUD life read first copies max life
        // (Player+0x2BC) into life (Player+0x2B8).
        [0x800F6830] =
        [
            ("r0 = MemoryInline::FlatRead32((r4 + 696));",
             "if (SinCheatOn(kSinCheatInfiniteHp)) MemoryInline::FlatWrite32((r4 + 696), MemoryInline::FlatRead32((r4 + 700)));\n    r0 = MemoryInline::FlatRead32((r4 + 696));"),
        ],
        // Quick Charge + Quick Launching [ZiT], 04066630: GunSight::recoverChargeCnt `subf r0,r6,r0` -> `subf r0,r0,r0`.
        [0x800665D8] =
        [
            ("r0 = (r0 - r6);", "r0 = SinCheatOn(kSinCheatQuickCharge) ? 0u : (r0 - r6);"),
        ],
        // Quick Charge + Quick Launching [ZiT], 04067B08: sight charge read `lhz r5,124(r3)` -> `li r5,0x3C00`.
        [0x80067ADC] =
        [
            ("r5 = MemoryInline::FlatRead16((r3 + 124));",
             "r5 = SinCheatOn(kSinCheatQuickCharge) ? 0x3C00u : MemoryInline::FlatRead16((r3 + 124));"),
        ],
        // Invincible: ObjHit::decLife subtracts the hit from life (+0x1C) with Ng::x32::operator-= (0x8002F998),
        // which the Dolphin code does not reach. For a player's ObjHit the subtracted amount becomes zero.
        [0x800A3DD0] =
        [
            // Stack copy of the amount that operator-= then subtracts from life (r31 + 28).
            ("MemoryInline::FlatWriteRam32((r1 + 48), r0);",
             "MemoryInline::FlatWriteRam32((r1 + 48), SinCheatInvincibleBlocks(r31 + 28, 1, 0) ? 0u : r0);"),
        ],
        // Invincible: direct ObjHit life stores (ObjHit::setLife and two ObjHit helpers) may not lower a player's life.
        [0x800A42C0] =
        [
            ("MemoryInline::FlatWrite32((r31 + 28), r0);",
             "if (!SinCheatInvincibleBlocks(r31 + 28, MemoryInline::FlatRead32((r31 + 28)), r0)) MemoryInline::FlatWrite32((r31 + 28), r0);"),
        ],
        [0x800A327C] =
        [
            ("MemoryInline::FlatWrite32((r31 + 28), r3);",
             "if (!SinCheatInvincibleBlocks(r31 + 28, MemoryInline::FlatRead32((r31 + 28)), r3)) MemoryInline::FlatWrite32((r31 + 28), r3);"),
        ],
        [0x800A22D8] =
        [
            ("MemoryInline::FlatWrite32((r3 + 28), r6);",
             "if (!SinCheatInvincibleBlocks(r3 + 28, MemoryInline::FlatRead32((r3 + 28)), r6)) MemoryInline::FlatWrite32((r3 + 28), r6);"),
        ],
        // Speed Up [ZiT], C2 at 80078898: movement speed (r27+0x4D0) is forced to 4.0 before it is read.
        [0x80078210] =
        [
            ("f2.d = MemoryInline::FlatReadFloat32((r27 + 1232));",
             "if (SinCheatOn(kSinCheatSpeedUp)) MemoryInline::FlatWriteFloat32((r27 + 1232), 4.0);\n    f2.d = MemoryInline::FlatReadFloat32((r27 + 1232));"),
        ],
    };

    // Leaf functions (patched in their own body, state-free variants and every inlined copy).
    private static readonly Dictionary<uint, (string From, string To)[]> Leaves = new()
    {
        // Invincible [ZiT], 0402F978: Ng::x32::operator+= store `stw r0,0(r3)` -> nop. Scoped to the players
        // (life loss and Player::eventDamage2's +456 accumulator) so enemies, pickups and score keep working.
        [0x8002F96C] =
        [
            ("MemoryInline::FlatWrite32(r3, r0);", "if (!SinCheatInvincibleBlocks(r3, r5, r0)) MemoryInline::FlatWrite32(r3, r0);"),
            ("MemoryInline::FlatWrite32(cached_r3, cached_r0);",
             "if (!SinCheatInvincibleBlocks(cached_r3, cached_r5, cached_r0)) MemoryInline::FlatWrite32(cached_r3, cached_r0);"),
        ],
        // Invincible: Ng::x32::operator-= (0x8002F998) is the other way life falls; dropped for a player's life only.
        [0x8002F998] =
        [
            ("MemoryInline::FlatWrite32(r3, r0);",
             "if (!SinCheatInvincibleBlocks(r3, MemoryInline::FlatRead32(r3), r0)) MemoryInline::FlatWrite32(r3, r0);"),
            ("MemoryInline::FlatWrite32(cached_r3, cached_r0);",
             "if (!SinCheatInvincibleBlocks(cached_r3, MemoryInline::FlatRead32(cached_r3), cached_r0)) MemoryInline::FlatWrite32(cached_r3, cached_r0);"),
        ],
        // Quick Charge + Quick Launching [ZiT], 0406658C: charge refill `lhz r4,124(r3)` -> `li r4,0x3C00`.
        [0x8006658C] =
        [
            ("r4 = MemoryInline::FlatRead16((r3 + 124));",
             "r4 = SinCheatOn(kSinCheatQuickCharge) ? 0x3C00u : MemoryInline::FlatRead16((r3 + 124));"),
        ],
        // Add (Amount) to Destroyed [Skiller], 040F2F98: `addi r0,r4,1` -> `addi r0,r4,amount`.
        [0x800F2F88] =
        [
            ("r0 = (r4 + 1);", "r0 = (r4 + SinCheatDestroyedStep());"),
        ],
    };

    public static string Lower(uint address, string source)
    {
        var changed = false;
        if (Sites.TryGetValue(address, out var edits))
        {
            foreach (var (from, to) in edits)
            {
                if (Count(source, from) != 1)
                    throw new InvalidDataException($"Unexpected cheat instruction shape at {address:X8}: {from}");
                source = source.Replace(from, to, StringComparison.Ordinal);
            }
            changed = true;
        }
        foreach (var (leaf, leafEdits) in Leaves)
        {
            if (leaf == address)
            {
                if (Count(source, leafEdits[0].From) < 1)
                    throw new InvalidDataException($"Unexpected cheat leaf shape at {address:X8}: {leafEdits[0].From}");
                foreach (var (from, to) in leafEdits) source = source.Replace(from, to, StringComparison.Ordinal);
                changed = true;
                continue;
            }
            var begin = $"// inline leaf 0x{leaf:X8} ";
            var end = $"// end of inlined leaf 0x{leaf:X8}";
            var start = source.IndexOf(begin, StringComparison.Ordinal);
            while (start >= 0)
            {
                var stop = source.IndexOf(end, start, StringComparison.Ordinal);
                if (stop < 0)
                    throw new InvalidDataException($"Unterminated inlined cheat leaf {leaf:X8} in {address:X8}");
                var region = source[start..stop];
                var patched = region;
                foreach (var (from, to) in leafEdits) patched = patched.Replace(from, to, StringComparison.Ordinal);
                if (ReferenceEquals(patched, region) || patched == region)
                    throw new InvalidDataException($"Unexpected inlined cheat leaf {leaf:X8} shape in {address:X8}");
                source = string.Concat(source.AsSpan(0, start), patched, source.AsSpan(stop));
                changed = true;
                start = source.IndexOf(begin, start + patched.Length, StringComparison.Ordinal);
            }
        }
        return changed ? Include + source : source;
    }

    private static int Count(string source, string text) => source.Split(text, StringSplitOptions.None).Length - 1;
}
