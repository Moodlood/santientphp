# ==============================================================================
# SantientPHP Clean Install, v0.3.3 Upgrade, and Uninstall Verification (Windows)
# ==============================================================================

[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"

$RepoRoot = (Get-Item $PSScriptRoot).Parent.FullName
$SandboxRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("sph_install_verify_" + [System.Guid]::NewGuid().ToString("N"))
$InstallDir = Join-Path $SandboxRoot "SantientPHP"
$DriveCLink = Join-Path $SandboxRoot "SantientPHP_Link"

try {
    New-Item -ItemType Directory -Path $SandboxRoot -Force | Out-Null

    Write-Host "==> 1. Verifying clean install into sandbox: $InstallDir"
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $RepoRoot "install.ps1") `
        -InstallDir $InstallDir -DriveCLink $DriveCLink `
        -SkipBuild -NoJunction -NoPathUpdate -NoAssociation -NoRegistry -SkipResourceCheck -NoElevate -Quiet
    if ($LASTEXITCODE -ne 0) { throw "Clean install failed with exit code $LASTEXITCODE" }

    foreach ($rel in @("bin\sphc.exe", "bin\sph.exe", "bin\santientphp.exe", "lib\libsph_core.a", "stdlib\std\core.sph", "sph.ini")) {
        $p = Join-Path $InstallDir $rel
        if (-not (Test-Path $p)) { throw "Missing installed artifact: $p" }
    }

    $verOut = & (Join-Path $InstallDir "bin\sphc.exe") --version | Out-String
    if ($verOut -notmatch "0\.3\.5") { throw "Expected installed version 0.3.5, got: $verOut" }

    $testExe = Join-Path $SandboxRoot "hello_installed.exe"
    & (Join-Path $InstallDir "bin\sphc.exe") build -O2 (Join-Path $InstallDir "examples\hello.sph") -o $testExe
    if ($LASTEXITCODE -ne 0) { throw "Installed sphc failed to compile hello.sph" }
    & $testExe | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Compiled hello_installed.exe failed" }

    Write-Host "==> 2. Simulating upgrade from v0.3.4 -> v0.3.5"
    Set-Content -Path (Join-Path $InstallDir "VERSION_MARKER") -Value "0.3.4" -NoNewline
    Copy-Item (Join-Path $RepoRoot "sph.ini-development") (Join-Path $InstallDir "sph.ini") -Force
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $RepoRoot "install.ps1") `
        -InstallDir $InstallDir -DriveCLink $DriveCLink `
        -SkipBuild -NoJunction -NoPathUpdate -NoAssociation -NoRegistry -SkipResourceCheck -NoElevate -Quiet
    if ($LASTEXITCODE -ne 0) { throw "Upgrade install failed with exit code $LASTEXITCODE" }
    $verUpgraded = & (Join-Path $InstallDir "bin\sphc.exe") --version | Out-String
    if ($verUpgraded -notmatch "0\.3\.5") { throw "Expected upgraded version 0.3.5, got: $verUpgraded" }

    Write-Host "==> 3. Verifying clean uninstallation"
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $RepoRoot "uninstall.ps1") `
        -InstallDir $InstallDir -DriveCLink $DriveCLink `
        -Uninstall -NoPathUpdate -NoRegistry -NoElevate -Quiet
    if ($LASTEXITCODE -ne 0) { throw "Uninstall failed with exit code $LASTEXITCODE" }
    if (Test-Path (Join-Path $InstallDir "bin\sphc.exe")) {
        throw "Uninstall left bin\sphc.exe behind"
    }

    Write-Host "[OK] Clean install, v0.3.4 -> v0.3.5 upgrade, and uninstall verified cleanly."
} finally {
    if (Test-Path $SandboxRoot) {
        Remove-Item -Path $SandboxRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

