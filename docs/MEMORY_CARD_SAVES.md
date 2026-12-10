# PS2 Memory Card Save Guidelines (PCSX2, AetherSX2, NetherSX2 & Real Hardware)

This document describes PS2 Memory Card conventions and pitfalls that every AthenaEnv game (both JavaScript and `RUNTIME=native` C apps) must follow so saves persist reliably across real PS2 hardware and PS2 emulators (PCSX2, AetherSX2, NetherSX2).

---

## 1. Save Directory Naming & Folder Memory Card Filtering

### The Problem
**PCSX2**, **AetherSX2**, and **NetherSX2** (mobile PS2 emulators) support **Folder Memory Cards**, which are commonly enabled by default on Android.

When booting an ISO, the emulator derives the disc serial from `SYSTEM.CNF`:

```text
BOOT2 = cdrom0:\BREW_000.04;1   ->   Serial: BREW-00004
BOOT2 = cdrom0:\BREW_000.05;1   ->   Serial: BREW-00005
```

When indexing a Folder Memory Card, the emulator applies a per-game directory filter matching that serial:

```text
FolderMcd: Indexing slot 0 with filter "BREW-00004".
```

Only top-level save directories whose name **contains the disc serial** are mounted into the virtual Memory Card on boot. If a game saves to a directory that does **not** contain its serial (for example `/CHAOSFAC2` or `/ZOMBIECUBES`):

1. **First run:** Creating and writing files succeeds normally in memory and flushes to disk.
2. **Next run (after exiting and re-entering the game):** The Folder Memory Card filter hides the directory because its name does not match the serial. The game sees no save file and restarts progress from scratch.

### The Rule
Always include the disc serial (with hyphen, matching `SYSTEM.CNF` / PCSX2 serial format) in the top-level save directory name, keeping the total name **at most 32 ASCII characters**:

| Game | `SYSTEM.CNF` Boot File | Disc Serial | Save Directory |
| --- | --- | --- | --- |
| Chaos Faction 2 | `BREW_000.04` | `BREW-00004` | `/BREW-00004-CF2` |
| Zombie Cubes | `BREW_000.05` | `BREW-00005` | `/BREW-00005-ZC` |
| Commercial PS2 standard | `SLUS_200.01` | `SLUS-20001` | `/BASLUS-20001...` |

### Migrating Existing Saves
If a game previously shipped with a non-serial directory (e.g. `/MYGAME`), keep backward compatibility for existing 8 MiB `.ps2` images and real PS2 Memory Cards:

1. **On read:** Try `/BREW-000XX-SHORT/<file>` first; if `NOT_FOUND`, fall back to `/MYGAME/<file>`.
2. **On write:** Always write to `/BREW-000XX-SHORT/<file>` (with `icon.sys` and icon `.ico` files).
3. **On delete/reset:** Remove the target file from both the primary and legacy directories.

---

## 2. Unformatted Memory Cards

Newly created 8 MiB `.ps2` card images and newly created Folder Memory Cards report:

- `connected == true`
- `type == ATHENA_MEMCARD_TYPE_PS2` (`"ps2"`)
- `formatted == false` (`ATHENA_MEMCARD_ERR_UNFORMATTED` / `"UNFORMATTED"`)

If a game simply checks `info.formatted` and returns `false` without formatting or prompting, saving will be silently disabled on brand-new virtual cards.

### Recommended Handling
- **Interactive UI (recommended when the game has a save prompt):** Catch `UNFORMATTED` and ask the user to format via `SaveGame.format()` (JS) or `athena_memcard_format(port)` (C).
- **Silent auto-save games (e.g. Flash `SharedObject` ports):** Check all slots for an already-formatted PS2 card first; only if **no** slot has a formatted card, format an unformatted PS2 card at most once per port per session.

---

## 3. Slot 1 & Slot 2 Fallback

Do not hardcode port `0` (`mc0:`) exclusively. Players on mobile emulators or dual-card setups frequently have a formatted Memory Card only in Slot 2 (`mc1:`, port `1`).

Recommended port-selection order:

1. Scan ports `0` (`mc0:`) then `1` (`mc1:`) for a **formatted** PS2 Memory Card.
2. If none is found, scan ports `0` then `1` for an **unformatted** PS2 Memory Card (format or prompt).
3. Pass the selected `port` consistently to `athena_memcard_read_file`, `athena_memcard_write_file`, `athena_memcard_job_write`, and `athena_memcard_remove`.

---

## 4. Safe Writes & PS2 Browser Metadata

- Use `create_dirs = true` and `atomic = true` (`AthenaMemcardWriteOptions` in C, `{ createDirs: true, atomic: true }` in JS) so a power loss or sudden app close on mobile cannot leave a half-written save file.
- Always write a valid `icon.sys` (via `athena_memcard_build_icon_sys` / `MemoryCard.createIconSys`) and at least one `.ico` file inside the save directory so the save displays cleanly in the PS2 Browser and emulator Memory Card Manager.
- Log the exact error code (`athena_memcard_error_code(rc)` / `err.code`) when a read, write, or async job fails so emulator or hardware issues can be diagnosed quickly.

---

## 5. Reference Pattern (Native C)

```c
#define SAVE_DIR        "/BREW-000XX-GAME"
#define LEGACY_SAVE_DIR "/MYGAME"

static int active_port = -1;
static int format_tried[ATHENA_MEMCARD_PORTS];

static int select_memcard_port(void) {
    if (athena_memcard_prepare() != ATHENA_MEMCARD_OK) return -1;

    /* 1. Prefer an already-formatted PS2 card in Slot 1, then Slot 2. */
    for (int p = 0; p < ATHENA_MEMCARD_PORTS; p++) {
        AthenaMemcardInfo info;
        if (athena_memcard_get_info(p, &info) == ATHENA_MEMCARD_OK &&
            info.type == ATHENA_MEMCARD_TYPE_PS2 && info.formatted) {
            active_port = p;
            return p;
        }
    }

    /* 2. Format a brand-new unformatted PS2 card at most once per port. */
    for (int p = 0; p < ATHENA_MEMCARD_PORTS; p++) {
        if (format_tried[p]) continue;
        AthenaMemcardInfo info;
        if (athena_memcard_get_info(p, &info) == ATHENA_MEMCARD_OK &&
            info.type == ATHENA_MEMCARD_TYPE_PS2 && !info.formatted) {
            format_tried[p] = 1;
            if (athena_memcard_format(p) == ATHENA_MEMCARD_OK) {
                active_port = p;
                return p;
            }
        }
    }

    active_port = -1;
    return -1;
}
```
