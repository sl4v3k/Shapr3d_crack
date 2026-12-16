# Universal Shapr3D Patcher

A small in-memory patcher for **Shapr3D 26.x** (UWP / .NET Native). It finds the
code and the licence objects through byte patterns instead of hard-coded
addresses, so the same executable can be reused after a Shapr3D update (as long
as the patterns still match).

> Use it only on your own computer and at your own risk. The patcher modifies the
> memory of the running app; it does not change any data on Shapr3D's servers.

## My Crackme #1 (educational)

A small reverse-engineering exercise: a self-contained binary with a fake license check, built for learning purposes.

Educational use only. This project targets a binary is intended solely as a reversing/patching exercise. It is not designed for, and must not be used against, any commercial software. No license keys, DRM, or third-party products are involved.

## Tested on

- 26.221.12592.0 #7a32df34
- 26.230.12636.0 #8b646307
- 26.231.12704.0 #965bd644

## Requirements

- Windows 10/11 (x64)
- Shapr3D 26.x installed
- Administrator rights for the regular `UniversalShapr3DPatcher.exe` (its manifest
  requests elevation); `UniversalShapr3DPatcher_noadmin.exe` runs without UAC

## How to use — step by step

**Order matters: start the patcher first, then Shapr3D.** The code patches are
written into the running process when the patcher attaches, and Shapr3D builds
the project page only once.

1. **Close Shapr3D** if it is running.
2. **Run `run.bat`** (double-click). For no UAC prompt use `run-noadmin.bat`
   — same menu, no-admin build.
3. **Choose a plan `0`–`5`** and press Enter. Windows may show a UAC prompt
   (the regular EXE requires administrator rights).
4. **Wait for** `Waiting for Shapr3D.exe...`. Keep the patcher window
   open — it holds the plan and the patches.
5. **Start Shapr3D.** The patcher finds the process and prints the PID, the DLL
   base, the patch list (including `bubble gate`), the licence layout and then
   `Watch mode` + `[+] subscription state ... plan=...`.
6. **Check the dashboard**: the team card shows the selected plan (e.g.
   "Studio • 1 member") and the right button ("Invite Members…" for paid plans
   except Edu, "Upgrade" for Basic/Free and Edu).
7. **Leave the patcher running** while you work. It keeps the plan applied after
   an account refresh and after a Shapr3D restart (it waits for the new process).
8. **When done**: close Shapr3D first, then the patcher window.
9. **If the bar is still there**: the patcher was started after the project page
    was built. Close Shapr3D and start it again with the patcher running.

Or from the command line:

```bat
UniversalShapr3DPatcher.exe --plan 4
UniversalShapr3DPatcher.exe --plan 4 --once
UniversalShapr3DPatcher.exe --plan 1 --no-wait
```

> The no-UAC build works the same way: run **`run-noadmin.bat`** (same plan menu,
> no UAC) or `UniversalShapr3DPatcher_noadmin.exe --plan N` directly.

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
(e.g. "Studio • 1 member") and the button reads **"Invite Members…"** instead of
"Upgrade…". Basic/Free and Edu intentionally keep the "Upgrade…" button.

What you should see with the patcher running:

| plan | dashboard card | button | banner in a project |
|---:|---|---|---|
| 0 Basic/Free | "Free • 1 member" | "Upgrade" | none |
| 1 Pro | "Pro • 1 member" | "Invite Members" | none |
| 2 Edu | "Edu • 1 member" | "Upgrade" | "For Educational Purposes Only" (Edu bubble, app behaviour) |
| 3 Solo | "Solo • 1 member" | "Invite Members" | none |
| 4 Studio | "Studio • 1 member" | "Invite Members" | none |
| 5 Custom | "Custom Plan • 1 member" | "Invite Members" | none |

## Two executables, two launchers

There are two builds of the same patcher, each with its own launcher:

| EXE | launcher | manifest | when to use |
|---|---|---|---|
| `UniversalShapr3DPatcher.exe` | `run.bat` | `requireAdministrator` | normal use; Windows shows a UAC prompt |
| `UniversalShapr3DPatcher_noadmin.exe` | `run-noadmin.bat` | `asInvoker` | no UAC prompt; handy for testing |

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
--dump-account      show the detected account/licence/team objects and plans
--scan-file DLL     analyze a Shapr3D.dll without running Shapr3D
```

Diagnostic options (not needed for normal use):

```text
--sub-tier 0..5     force a raw subscription tier instead of the plan mapping
--sub-field o=v     write an extra 4-byte field into the licence block
--sub-qword o=v     write an extra 8-byte field into the licence block
--no-subscription   do not write the licence block (tests the banner patch alone)
```

## What it does (short version)

- import JT/NX/CATIA/Creo/Solid Edge
- Fills the app's real licence object (`MTUserProperties` + `Nullable<SubscriptionInfo>`)
  with the selected plan, so plan-dependent logic sees a real subscription.
- Hides the "Limited Access Version" banner in the editor. The project page keeps
  its own copy of the licence and copies it only once, sometimes before the
  account is loaded; a small `bubble gate` patch sends such an empty copy through
  the same "no bubble" state as a valid licence without an expiry date. A page
  that did get a full copy keeps the app's normal behaviour (for Edu that is the
  "For Educational Purposes Only" bubble).
- Sets the selected plan on every internal team/account clone, so the UI and
  feature checks see the same plan.
- Makes the dashboard show the selected plan name and the correct
  "Invite Members…" / "Upgrade…" button label.
- Unlocks project creation, import, export and other plan-gated actions with a
  few small signature-based code patches.
- Uses signature/`.pdata` based lookups instead of fixed addresses, so the
  same executable keeps working after Shapr3D updates move code around.
  Verified with 26.221, 26.230 and 26.231 (plans 0–5).

## Troubleshooting

- **"Shapr3D.exe is not running"** — the patcher waits for Shapr3D; start the
  app, or drop `--no-wait` if you used it.
- **Access denied** — run the patcher as Administrator.
- **The banner is still there** — the patcher was started after the project page
  was created. Restart Shapr3D with the patcher already running.
- **After a Shapr3D update some patches are "not found"** — run
  `UniversalShapr3DPatcher.exe --scan-file "C:\...\Shapr3D.dll"`. Each line
  should show a match; a `not found` line means that particular signature needs
  an update, while the remaining patches still work.

## Notes and limitations

- This is a client-side patch. It does not bypass restrictions that Shapr3D
  verifies only on its servers.
- The button label patch changes only which localized title the button shows;
  the click action is whatever the installed UI version assigns to it.
- Everything happens in memory. No files or Shapr3D databases are modified.

## Building (for developers)

Visual Studio 2022 (x64) is required:

```bat
build.bat
build_noadmin.bat
```

`build_noadmin.bat` produces `UniversalShapr3DPatcher_noadmin.exe` with an
`asInvoker` manifest (no UAC prompt).
