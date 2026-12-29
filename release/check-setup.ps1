# Installs the setup, looks at what it set, and removes it again. For the
# build machine: it changes this account's sign-in and ends a Zandex desktop
# that runs, so it wants -Yes anywhere else.
param([Parameter(Mandatory)] [string] $Msi, [switch] $Yes)
if (-not $env:GITHUB_ACTIONS -and -not $Yes) { throw 'This installs and removes Zandex on this account: pass -Yes.' }
$failed = 0
function Check($name, $ok) { if ($ok) { "ok   $name" } else { "FAIL $name"; $script:failed++ } }
function Setup($action, $more) {
    $log = Join-Path $env:TEMP 'zandex-setup.log'
    $run = Start-Process msiexec -ArgumentList (@($action, "`"$Msi`"", '/qn', '/l*v', "`"$log`"") + $more) -PassThru -Wait
    if ($run.ExitCode) { Get-Content $log -Tail 60 | Out-Host }
    $run.ExitCode -eq 0
}
$Msi = (Resolve-Path $Msi).Path
$folder = Join-Path $env:LOCALAPPDATA 'Programs\Zandex'
$sign = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$winE = 'HKCU:\Software\Classes\CLSID\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\shell\opennewwindow\command'
function AtSignIn { (Get-ItemProperty $sign -ErrorAction Ignore).ZandexDesktop }

Check 'it installs' (Setup '/i')
Check 'the desktop is there' ((Test-Path "$folder\ZandexDesktop.exe") -and (Test-Path "$folder\System\Assets\fonts\Inter-Regular.ttf"))
Check 'it starts at sign-in' ((AtSignIn) -eq "`"$folder\ZandexDesktop.exe`" --sign-in")
Check 'the apps are there' ((Test-Path "$folder\files.exe") -and (Test-Path "$folder\Apps\Files\app.json"))
$key = Get-Item $winE -ErrorAction Ignore
Check 'Win+E opens Files' ($key -and $key.GetValue('') -eq "`"$folder\files.exe`"" -and $key.GetValue('DelegateExecute') -eq '')
$links = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Zandex *.lnk'
Check 'they are in the Start menu' ((Get-ChildItem $links -ErrorAction Ignore).Count -gt 10)
Check 'it is removed' (Setup '/x')
Check 'nothing of it stays' (-not (Test-Path $folder) -and -not (AtSignIn) -and -not (Test-Path $winE) -and -not (Test-Path $links))
Check 'it installs without the default desktop' (Setup '/i' @('ADDLOCAL=Desktop'))
Check 'then the apps, sign-in and Win+E are left alone' (-not (Test-Path "$folder\files.exe") -and (Test-Path "$folder\ZandexDesktop.exe") -and -not (AtSignIn) -and -not (Test-Path $winE))
Check 'and that is removed too' ((Setup '/x') -and -not (Test-Path $folder))
"[setup-check] SCORE fail=$failed"
exit [int]($failed -gt 0)
