<#
.SYNOPSIS
    Builds SkyAI (native C++20 + SDL3 + Dear ImGui + in-process libllama) on Windows.
.DESCRIPTION
    Auto-detects Visual Studio 2022/2026 C++ Build Tools, bundled Ninja, and CUDA Toolkit (SM 7.5).
    Outputs SkyAI.exe into S:\_AI\SkyAI\bin\ and runs --self-test to verify.
#>
[CmdletBinding()]
param(
    [switch]$Cuda,
    [switch]$CpuOnly,
    [switch]$NoVulkan,
    [switch]$OpenVINO,
    [switch]$Hexagon,
    [switch]$Clean,
    [int]$Jobs = 0
)

$ErrorActionPreference = "Stop"

$RootDir  = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RootDir "build"
$BinDir   = Join-Path $RootDir "bin"

Write-Host "=== SkyAI Windows Build ===" -ForegroundColor Cyan
Write-Host "Root:  $RootDir"
Write-Host "Build: $BuildDir"
Write-Host "Bin:   $BinDir"

# 1. Locate Visual Studio C++ tools via vswhere
$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found. Please install Visual Studio 2022 (Desktop development with C++)."
}

$vsPath = & $vswhere -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath |
    Where-Object { $_ -like "*2022*" } | Select-Object -First 1
if (-not $vsPath) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
}
if (-not $vsPath) {
    throw "No Visual Studio installation with C++ x64 tools found."
}
Write-Host "Visual Studio: $vsPath"

# 2. Import MSVC x64 developer environment into this PowerShell session
$vsDevCmd = Join-Path $vsPath "Common7\Tools\VsDevCmd.bat"
if (-not (Test-Path $vsDevCmd)) {
    throw "VsDevCmd.bat not found at $vsDevCmd"
}
$cmdLine = 'call "' + $vsDevCmd + '" -arch=amd64 -host_arch=amd64 -no_logo && set'
$envLines = cmd /c $cmdLine
foreach ($line in $envLines) {
    if ($line -match "^([^=]+)=(.*)$") {
        [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
    }
}

# 3. Locate Ninja (prefer PATH, fallback to VS bundled Ninja)
$ninjaPath = (Get-Command ninja -ErrorAction SilentlyContinue).Source
if (-not $ninjaPath) {
    $vsNinja = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    if (Test-Path $vsNinja) {
        $ninjaPath = $vsNinja
        $env:PATH = "$(Split-Path $vsNinja);$env:PATH"
    }
}

# 4. CUDA mode
$cudaMode = "AUTO"
if ($Cuda) { $cudaMode = "ON" }
elseif ($CpuOnly) { $cudaMode = "OFF" }

$nvcc = Get-Command nvcc -ErrorAction SilentlyContinue
if ($cudaMode -eq "ON" -and -not $nvcc) {
    throw "-Cuda specified, but nvcc was not found in PATH. Install NVIDIA CUDA Toolkit first."
}
if ($nvcc) {
    Write-Host "CUDA Toolkit: $($nvcc.Source)" -ForegroundColor Green
} else {
    Write-Host "CUDA Toolkit: not installed -> building CPU backend (install CUDA Toolkit and re-run with -Cuda for RTX 2060 SUPER GPU acceleration)" -ForegroundColor Yellow
}

# Vulkan SDK (installed under S:\_AI\VulkanSDK on SP-MAIN)
if (-not $NoVulkan) {
    if (-not $env:VULKAN_SDK -and (Test-Path "S:\_AI\VulkanSDK\Include\vulkan\vulkan.h")) {
        $env:VULKAN_SDK = "S:\_AI\VulkanSDK"
    }
    if ($env:VULKAN_SDK) {
        Write-Host "Vulkan SDK: $env:VULKAN_SDK" -ForegroundColor Green
        $env:PATH = "$env:VULKAN_SDK\Bin;$env:PATH"
    } else {
        Write-Host "Vulkan SDK: not found (set VULKAN_SDK or install to S:\_AI\VulkanSDK)" -ForegroundColor Yellow
    }
}

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "Cleaning $BuildDir ..."
    Remove-Item -Recurse -Force $BuildDir
}

if (-not (Test-Path $BinDir)) {
    New-Item -ItemType Directory -Path $BinDir | Out-Null
}

# 5. Configure CMake
$cmakeArgs = @(
    "-S", $RootDir,
    "-B", $BuildDir,
    "-DCMAKE_BUILD_TYPE=Release",
    "-DSKYAI_CUDA=$cudaMode",
    "-DSKYAI_VULKAN=$(if ($NoVulkan) { 'OFF' } else { 'ON' })",
    "-DSKYAI_OPENVINO=$(if ($OpenVINO) { 'ON' } else { 'OFF' })",
    "-DSKYAI_HEXAGON=$(if ($Hexagon) { 'ON' } else { 'OFF' })"
)
if ($ninjaPath) {
    Write-Host "Generator: Ninja ($ninjaPath)"
    $cmakeArgs += @("-G", "Ninja")
} else {
    Write-Host "Generator: Visual Studio 17 2022"
    $cmakeArgs += @("-G", "Visual Studio 17 2022", "-A", "x64")
}

& cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)" }

# 6. Build Release
$buildArgs = @("--build", $BuildDir, "--config", "Release")
if ($Jobs -gt 0) {
    $buildArgs += @("--parallel", "$Jobs")
} else {
    $buildArgs += "--parallel"
}
& cmake @buildArgs
if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)" }

# 7. Copy binary (and any runtime DLLs if built with CUDA) into bin/
$exeCandidates = @(
    (Join-Path $BuildDir "SkyAI.exe"),
    (Join-Path $BuildDir "Release\SkyAI.exe")
)
$builtExe = $exeCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $builtExe) {
    throw "Build succeeded but SkyAI.exe not found in $BuildDir"
}

$destExe = Join-Path $BinDir "SkyAI.exe"
Copy-Item -Force $builtExe $destExe
Get-ChildItem (Split-Path $builtExe) -Filter "*.dll" -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item -Force $_.FullName $BinDir
}

Write-Host "Copied -> $destExe" -ForegroundColor Green

# 8. Run headless self-test
Write-Host "=== Running SkyAI --self-test ===" -ForegroundColor Cyan
& $destExe --self-test
if ($LASTEXITCODE -ne 0) { throw "SkyAI --self-test failed ($LASTEXITCODE)" }
Write-Host "=== SkyAI Build & Self-Test PASSED ===" -ForegroundColor Green
