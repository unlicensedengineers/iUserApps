# Releases

Every push to `main` runs `.github/workflows/release.yml`, which makes a GitHub release `build-N`:

- `Apps_Windows-N.zip`: the Zandex desktop for Windows and the apps
- `Zandex-Setup-N.msi`: the same as a setup, for one user, without administrator rights
- `Apps_Linux-N.zip`: the apps

The setup's choices: the Zandex desktop, *Use it as the default desktop* (starts at sign-in),
the apps, *Open Files with Win+E*. All of it is taken back when Zandex is removed or changed under
Installed apps. Without a dialog: `msiexec /i Zandex-Setup-N.msi /qn ADDLOCAL=Desktop,DefaultDesktop`.

An app is in there once it is in `host/CMakeLists.txt` with its bundle; the desktop then uses it in
place of Windows' own (Files for File Explorer, Terminal, Notepad ...).

`ZANDEX_REPO` is the Zandex repository (assets and `build/`); in its checkout it needs no setting.

    python release/build-apps.py                  # into build/apps
    python release/pack.py windows --build 1      # into build/release (needs WiX, see the file)
    pwsh release/check-setup.ps1 -Msi FILE -Yes   # installs and removes it on this account
