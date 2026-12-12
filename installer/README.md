# Windows installer

`Kantoku.iss` is an [Inno Setup 6](https://jrsoftware.org/isinfo.php) script that
packages the Windows release binaries:

- `kantoku.exe` - the WebView2 GUI
- `kantoku-cli.exe` - CLI / TUI / JSONL RPC
- `kantoku-replay.exe` - replay evaluation tool (when it was built)
- `LICENSE`

The installer can add the installation directory to the **current user's** or
the **system** `PATH` (a task on the Tasks page) and removes the entry again on
uninstall. Existing `PATH` entries are preserved, duplicates are avoided, and
`REG_EXPAND_SZ` values such as `%SystemRoot%` are kept expandable.

## Build

From the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
```

The script configures a Visual Studio 2022 x64 build in `build\installer`, builds
`kantoku-cli`, `kantoku` and `kantoku-replay`, stages them in
`dist\win64`, and runs `ISCC.exe`.

Useful options:

```powershell
# Reuse binaries that were already built
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 -SkipBuild

# Point at a specific Inno Setup installation
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 `
    -IsccPath 'C:\Program Files (x86)\Inno Setup 6\ISCC.exe'
```

The setup executable is written to `dist\Kantoku-<version>-x64-setup.exe`.

## Compile the installer only

After the payload has been staged once:

```powershell
& 'C:\Users\<you>\AppData\Local\Programs\Inno Setup 6\ISCC.exe' installer\Kantoku.iss
```

Preprocessor values can be overridden on the command line:

```powershell
# Pass absolute paths: relative ones resolve against installer\ (ReleaseDir)
# and against ReleaseDir (OutputDir).
ISCC.exe /DAppVersion=0.2.0 "/DReleaseDir=$PWD\dist\win64" `
    "/DOutputDir=$PWD\dist" installer\Kantoku.iss
```

## Notes

- The packaging script enables `KANTOKU_STATIC_MSVC_RUNTIME` so the payload does
  not require the VC++ Redistributable.
- The GUI requires the Microsoft Edge **WebView2 Runtime**. The installer checks
  for it and offers to open the download page when it is missing; the CLI works
  without it.
- Per-user installs go to `%LOCALAPPDATA%\Programs\Kantoku`; all-users installs
  go to `%ProgramFiles%\Kantoku`.
