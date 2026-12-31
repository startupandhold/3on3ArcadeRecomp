# The launcher is now "NHL3on3 Launcher.exe". This file only starts it: the
# updater in older releases, and their NHL3on3 Launcher.bat, open this one.
Start-Process -FilePath (Join-Path $PSScriptRoot 'NHL3on3 Launcher.exe') -WorkingDirectory $PSScriptRoot
