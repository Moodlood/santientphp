# SantientPHP (.sph) Windows File Icon and Type Association Script
# Run this PowerShell script to associate .sph files with the SantientPHP icon in Windows Explorer.

$ErrorActionPreference = "Stop"

$IconPath = Join-Path $PSScriptRoot "sph.ico"
$SphcPath = (Resolve-Path (Join-Path $PSScriptRoot "..\..\build\bin\sphc.exe") -ErrorAction SilentlyContinue).Path

Write-Host "Registering SantientPHP (.sph) file icon in Windows Explorer..." -ForegroundColor Cyan
Write-Host "Icon: $IconPath"

# 1. Register .sph extension under current user
$ExtKey = "HKCU:\Software\Classes\.sph"
if (-not (Test-Path $ExtKey)) {
    New-Item -Path $ExtKey -Force | Out-Null
}
Set-ItemProperty -Path $ExtKey -Name "(Default)" -Value "SantientPHP.Source"
Set-ItemProperty -Path $ExtKey -Name "Content Type" -Value "text/plain"
Set-ItemProperty -Path $ExtKey -Name "PerceivedType" -Value "text"

$OpenWithProgidsKey = "$ExtKey\OpenWithProgids"
if (-not (Test-Path $OpenWithProgidsKey)) {
    New-Item -Path $OpenWithProgidsKey -Force | Out-Null
}
New-ItemProperty -Path $OpenWithProgidsKey -Name "SantientPHP.Source" -Value ([byte[]]@()) -PropertyType None -Force | Out-Null

# 2. Register ProgID and DefaultIcon
$ProgKey = "HKCU:\Software\Classes\SantientPHP.Source"
if (-not (Test-Path $ProgKey)) {
    New-Item -Path $ProgKey -Force | Out-Null
}
Set-ItemProperty -Path $ProgKey -Name "(Default)" -Value "SantientPHP Source File"

$DefaultIconKey = "$ProgKey\DefaultIcon"
if (-not (Test-Path $DefaultIconKey)) {
    New-Item -Path $DefaultIconKey -Force | Out-Null
}
Set-ItemProperty -Path $DefaultIconKey -Name "(Default)" -Value "$IconPath,0"

# Clear any stale Explorer UserChoice override (which overrides DefaultIcon in Windows 10/11)
$UserChoiceKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.sph\UserChoice"
if (Test-Path $UserChoiceKey) {
    Remove-Item -Path $UserChoiceKey -Force -ErrorAction SilentlyContinue
}

# 3. Add shell commands (Open/Run) if sphc.exe exists
if (-not $SphcPath) {
    $InstalledSphc = "C:\Program Files\SantientPHP\bin\sphc.exe"
    if (Test-Path $InstalledSphc) { $SphcPath = $InstalledSphc }
}
if ($SphcPath -and (Test-Path $SphcPath)) {
    $OpenCmdKey = "$ProgKey\shell\open\command"
    if (-not (Test-Path $OpenCmdKey)) {
        New-Item -Path $OpenCmdKey -Force | Out-Null
    }
    Set-ItemProperty -Path "$ProgKey\shell\open" -Name "(Default)" -Value "Run with SantientPHP (sphc)"
    Set-ItemProperty -Path $OpenCmdKey -Name "(Default)" -Value "`"$SphcPath`" run `"%1`""

    $RunCmdKey = "$ProgKey\shell\run_sph\command"
    if (-not (Test-Path $RunCmdKey)) {
        New-Item -Path $RunCmdKey -Force | Out-Null
    }
    Set-ItemProperty -Path "$ProgKey\shell\run_sph" -Name "(Default)" -Value "Run with SantientPHP (sphc)"
    Set-ItemProperty -Path $RunCmdKey -Name "(Default)" -Value "`"$SphcPath`" run `"%1`""
}

# 4. Notify Windows Shell to refresh file icons immediately
try {
    Add-Type -Namespace Win32 -Name ShellNotify -MemberDefinition @"
    [System.Runtime.InteropServices.DllImport("shell32.dll", CharSet = System.Runtime.InteropServices.CharSet.Auto)]
    public static extern void SHChangeNotify(int wEventId, uint uFlags, IntPtr dwItem1, IntPtr dwItem2);
"@ -ErrorAction SilentlyContinue
    [Win32.ShellNotify]::SHChangeNotify(0x08000000, 0x0000, [IntPtr]::Zero, [IntPtr]::Zero)
} catch {
    # Optional shell refresh
}

Write-Host "[OK] SantientPHP (.sph) file icon registered successfully!" -ForegroundColor Green
Write-Host "Restart Windows Explorer or refresh the folder to view updated icons."

