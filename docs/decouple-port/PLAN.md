# Decouple port to OpenTTD 15 (branch `decouple-15`)

Goal: re-implement Palo123's Decouple patch together with all sigiex changes
(sigiex 1.3 – 1.7.10) on top of the official OpenTTD 15.3 release.
Savegames of the 1.8-based sigiex build do NOT need to load (user's decision).

## Sources

| What | Where |
|------|-------|
| Base of this branch | OpenTTD tag `15.3` (14ec60f2), root commit of this branch |
| Old feature code | `SiMafry/openttd-yps`, branch `sigiex` (1.7.10 = 0aa6096) |
| Palo123 Decouple head | commit 251e5384 (2018-08-14) |
| Vanilla the Decouple branch started from | OpenTTD commit 7bd2fa3 (2018-05-17, "Feature: Add XAudio2 driver") |
| Reference diff, all features | `decouple-full.diff` = vanilla 7bd2fa3 `src/` → sigiex 1.7.10 `src/` (lang excluded) |
| Reference strings | `decouple-lang-english.diff`, `decouple-lang-czech.diff` |

Size: ~5 500 added lines; train_cmd.cpp ~3 100, order_gui.cpp ~800,
order_cmd.cpp ~360, yapf_rail.cpp ~200, vehicle_gui.cpp ~190.

## Big differences 1.8 → 15 to keep in mind

- Orders: `OrderList::orders` is `std::vector<Order>`; no Order pool, no `next`
  pointers. Saved "hard orders" of wagon groups become `std::vector<Order>`.
- Commands: typed `Command<CMD_X>::Do/Post(...)` with `DoCommandFlags`, no p1/p2 packing.
- Strings: new `GetString(...)`/`GetEncodedString` system, no `SetDParam` in many places.
- Savegame: SaveLoad tables; new fields get a new `SLV_...` at the end of the
  version list (this build will not be savegame compatible with vanilla).
- Timers instead of OnTick/Day procs in many places; `TimerGameEconomy`.
- NewGRF engine code reorganised (variables 0x42/0xC6/0xF2 etc. handled differently).
- C++20, CMake; Windows cross build needs host tools (strgen, settingsgen).

## Stages (each ends with a playable Windows zip for the user)

1. **Real reversing** – train flipped as a whole (locomotive stays where it is),
   per-vehicle reversed flag, NewGRF immutables (`first_engine_type`), wagon-only
   trains (`IsFrontWagon`), consist checks; "Turn around" order (push / run around).
2. **Couple / decouple** – orders OT_GOTO_COUPLE, OT_WAIT_COUPLE, OT_DECOUPLE
   with all options (load flags, cargo, number of units, orders for first/second
   part, max wait days, same destination), YAPF/PBS search for the couple
   partner, speed limits, news on failure, order GUI.
3. **Wagon groups with hard own orders** (sigiex 1.7): group_anchor, hard orders,
   restore at decouple/sort, edit hook, vehicle list/group handling.
4. **Shunting yard**: sort decouple, yard depot storage, wait for load,
   cargo filter, hand-over, platform fit, run-around exit.
5. **Extras**: conditional orders "Number of vehicles" / "Free platforms",
   pushed-train warning, starting train waits for free track, clone wagon
   trains, order templates (1.7.10), Czech strings, README/CTI_ME.

## Status

- [x] Branch created from 15.3, reference diffs stored.
- [x] Stage 1 (sigiex15 0.1.0): reversing by flipping the chain (locomotive
      stays and pushes), front wagons as primary vehicles, kept NewGRF parent
      variables (savegame version SLV_DECOUPLE_REVERSE = 3001), "turn around"
      order (push / run around), "go to A, turn around, go to A" stops at once.
      AI companies always reverse the original way (their vehicle IDs stay).
      Savegame versions of this port start at 3000 (SLV_DECOUPLE_BASE), far
      above vanilla, so no vanilla build reads them as its own.
- [ ] Stage 2
- [ ] Stage 3
- [ ] Stage 4
- [ ] Stage 5
