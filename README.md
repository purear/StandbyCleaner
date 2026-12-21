# StandbyCleaner

A small tool that purges the Windows standby memory list. Native Win32, a single exe, no .NET or runtime required.

- Windows 7 and later; the 32-bit build runs on both 32- and 64-bit Windows
- How it works: periodically calls `NtSetSystemInformation(0x50, MemoryPurgeStandbyList, 4)` to drop the whole standby list; needs `SeProfileSingleProcessPrivilege`, held by the LocalSystem service account and by elevated administrators

## Download

Get `StandbyCleaner.exe` from [Releases](https://github.com/purear/StandbyCleaner/releases). The repository contains sources and scripts only; the exe is not committed.

## Files

| File | Purpose |
|---|---|
| `StandbyCleaner.exe` | the program, about 73 KB (from Releases) |
| `StandbyCleaner.c` | source; build command in the file header |
| `Install.bat` | install: double-click, elevates itself |
| `Uninstall.bat` | uninstall: double-click, elevates itself |

## Install / uninstall

**Install**: double-click `Install.bat` and accept the UAC prompt (the exe is not signed, so the publisher shows as "Unknown"). The program then:

1. removes the obsolete debug service `StandbyCleaner2` if present
2. creates the `StandbyCleaner` service (automatic start, LocalSystem); if the service already exists it only updates the path and start type and restarts it, so re-running is safe
3. records the current start type of SysMain, then disables and stops it
4. starts the service and prints `Service StandbyCleaner installed successfully.`

**Uninstall**: double-click `Uninstall.bat`. Stops and deletes the service, then restores the SysMain start type (and restarts it if it was automatic). If the service does not exist it simply says so.

About SysMain (Superfetch): it keeps putting read files back into the standby list, which cancels out this tool, so install disables it. The original start type is stored in the service's own registry key (the `SysMainStart` value) and disappears together with the service. Barely noticeable on SSDs; on hard disks you only lose application launch prefetching.

## Running

| Mode | How |
|---|---|
| Service (recommended, starts at boot) | `Install.bat` |
| Resident (no install) | double-click `StandbyCleaner.exe`: runs silently in the background with no window; stop it in Task Manager; does not restart after reboot |

Command line:

```
StandbyCleaner.exe                 no arguments: started by the Service Control Manager = service; otherwise = resident
StandbyCleaner.exe -i <ms>         purge interval, default 2000, minimum 100
StandbyCleaner.exe -install        install; add -i 5000 to bake the interval into the service
StandbyCleaner.exe -uninstall      uninstall
StandbyCleaner.exe -test           run one purge and show diagnostics
StandbyCleaner.exe -?              help
```

Exit codes: `0` success, `1` failure, `2` bad arguments, `1314` privilege not held. The service and a resident instance share one mutex, so they never run twice.

## Diagnostic output (-test)

```
StandbyCleaner diagnostic run, pid = 17364

[1] Resolving ntdll!NtSetSystemInformation ... OK
[2] Enabling SeProfileSingleProcessPrivilege ... OK
[3] Standby memory before ... 364 MB
[4] NtSetSystemInformation(0x50, MemoryPurgeStandbyList) ... NTSTATUS = 0x00000000 (STATUS_SUCCESS)
[5] Standby memory after ... 152 KB
```

`NTSTATUS` of `0x00000000` means the environment is fine.

## Verifying it works

Task Manager → Performance → Memory, watch the "Standby" value; or in PowerShell:

```powershell
Get-CimInstance Win32_PerfRawData_PerfOS_Memory | Select StandbyCache*
```

## Troubleshooting

1. `sc query StandbyCleaner` — STATE should be `RUNNING`.
2. `StandbyCleaner.exe -test`:
   - `[2] FAILED`, privilege not held: not run as administrator, or a group policy removed the privilege.
   - `NTSTATUS 0xC0000022 (STATUS_ACCESS_DENIED)`: privilege not enabled. Check that the service account is LocalSystem (`sc qc StandbyCleaner`); re-running `Install.bat` resets it to LocalSystem.
   - `NTSTATUS 0xC0000003 (STATUS_INVALID_INFO_CLASS)`: this Windows version does not support the call (older than Win7).
3. The service stops immediately with exit code 1314: the service account lacks the privilege, see above. Event Viewer → Windows Logs → System has the Service Control Manager entry.
4. No UAC prompt when double-clicking `Install.bat`: UAC is disabled (`EnableLUA=0`, common on Ghost images), or you are using the built-in Administrator without Admin Approval Mode. In such environments every program already runs with full rights, so no prompt is expected and the install completes normally.
5. Standby memory stays high: make sure SysMain is disabled (services.msc).

## Building from source

You need llvm-mingw or MinGW-w64 with the msvcrt runtime (Win7 ships `msvcrt.dll`; the ucrt flavour needs Windows 10 or an extra runtime). The 32-bit build is universal:

```
i686-w64-mingw32-gcc -O2 -static -mwindows -o StandbyCleaner.exe StandbyCleaner.c -ladvapi32 -luser32 -lshell32
```

For a 64-bit-only build replace the prefix with `x86_64-w64-mingw32`.
