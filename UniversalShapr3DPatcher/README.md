# Universal Shapr3D Patcher

A small in-memory patcher for **Shapr3D 26.x** (UWP / .NET Native). It works by
finding code and license objects through byte patterns instead of hard-coded
addresses, so the same executable can be reused after a Shapr3D update (as long
as the patterns still match).

> Use it only on your own computer and at your own risk. The patcher modifies the
> memory of the running app; it does not change any data on Shapr3D's servers.

# My Crackme #1 (educational)

A small reverse-engineering exercise: a self-contained binary with a fake
license check, built for learning purposes.

**Educational use only.** This project targets a binary is intended solely as a reversing/patching exercise. It is not designed for, and must not be used against, any commercial software. No license keys, DRM, or third-party products are involved.

## Tested On

- 26.221.12592.0 #7a32df34
- 26.230.12636.0 #8b646307
- 26.231.12704.0 #965bd644

## Observation

Patched Once, doesnt need patching on next run. Strange... please confirm and let me know.

## Requirements

- Windows 10/11 (x64)
- Shapr3D 26.x installed
- Administrator rights for the regular `UniversalShapr3DPatcher.exe` (its manifest
  requests elevation); `UniversalShapr3DPatcher_noadmin.exe` runs without UAC

## Two executables

There are two builds of the same patcher:

| file | manifest | when to use |
|---|---|---|
| `UniversalShapr3DPatcher.exe` | `requireAdministrator` | normal use; Windows shows a UAC prompt |
| `UniversalShapr3DPatcher_noadmin.exe` | `asInvoker` | no UAC prompt; handy for testing |

Both apply exactly the same patches. Writing to Shapr3D's memory also works
without administrator rights; the UAC prompt exists only because of the manifest
in the regular build.

You can use the no-admin build exactly like the regular one:

```bat
UniversalShapr3DPatcher_noadmin.exe --plan 4
UniversalShapr3DPatcher_noadmin.exe --plan 4 --once
UniversalShapr3DPatcher_noadmin.exe --plan 4 --no-wait
```

Notes:

- `--plan 4` selects Studio; the choice is also written to `plan.txt`, so a
  running watcher can switch plans later without a restart.
- If `OpenProcess` is denied (for example Shapr3D runs elevated or under another
  user), use `UniversalShapr3DPatcher.exe` as Administrator instead.

## Quick start

1. Start **Shapr3D**.
2. Run `run.bat` (double-click) and choose a plan `0`–`5`.
3. The patcher stays in the background and keeps the selected plan applied
   (also after the account refreshes or Shapr3D restarts).

Or from the command line:

```bat
UniversalShapr3DPatcher.exe --plan 4
UniversalShapr3DPatcher.exe --plan 4 --once
```

## Plans

| value | plan |
|---:|---|
| 0 | Basic / Free |
| 1 | Pro |
| 2 | Edu |
| 3 | Solo |
| 4 | Studio |
| 5 | Custom Plan |

With a paid plan (1, 3, 4, 5) the dashboard team card shows the correct plan name
(e.g. „Studio · 1 member”) and the button reads **„Invite Members…”** instead of
„Upgrade…”. Basic/Free and Edu intentionally keep the „Upgrade…” button.

## Changing the plan while the patcher is running

The patcher saves your choice to `plan.txt` next to the EXE. The running watcher
reads this file every 250 ms, so you do **not** need to restart it:

```bat
echo 3 > plan.txt
```

Starting a new instance with `--plan N` also updates `plan.txt`, so all running
copies stay in sync. If a patcher is already running, a new launch only updates
`plan.txt` and exits.

## Command-line options

```text
--plan 0..5         select a plan (without it you get an interactive menu)
--once              apply once and exit
--no-wait           fail instead of waiting for Shapr3D
--pid N             attach to a specific process
--no-code-patches   only set the plan, skip code patches
--dump-account      show the detected account/team objects and plans
--scan-file DLL     analyze a Shapr3D.dll without running Shapr3D
```

## What it does (short version)

- Removes the „Limited Access Version” banner and the upgrade/trial popups.
- Unlocks project creation, import, export and other plan-gated actions.
- Sets the selected plan on every internal team/account clone, so the UI and
  feature checks see the same plan.
- Makes the dashboard show the selected plan name and the correct
  „Invite Members…” button label.

## Troubleshooting

- **„Shapr3D.exe is not running”** — start Shapr3D first, or omit `--no-wait`.
- **Access denied** — run the patcher as Administrator.
- **After a Shapr3D update some patches are „not found”** — run
  `UniversalShapr3DPatcher.exe --scan-file "C:\...\Shapr3D.dll"` to see which
  signatures changed.

## Notes and limitations

- This is a client-side patch. It does not bypass restrictions that Shapr3D
  verifies only on its servers.
- The button label patch changes only which localized title the button shows;
  the click action is whatever the installed UI version assigns to it.
- Everything happens in memory. No files or Shapr3D databases are modified.
