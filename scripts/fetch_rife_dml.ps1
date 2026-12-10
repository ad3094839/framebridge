# Optional helper script to install MIT-licensed ONNX Runtime DirectML + RIFE weights
# for the DirectML Neural Frame Generation backend in FrameBridge.
# Usage: powershell -ExecutionPolicy Bypass -File scripts\fetch_rife_dml.ps1

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$OrtDir = Join-Path $RepoRoot "external\ort"
$BuildDir = Join-Path $RepoRoot "build"
$ModelsDir = Join-Path $BuildDir "models"

New-Item -ItemType Directory -Force -Path $OrtDir | Out-Null
New-Item -ItemType Directory -Force -Path $ModelsDir | Out-Null

Write-Host "[1/3] Downloading Microsoft.ML.OnnxRuntime.DirectML (1.20.1, MIT License)..."
$Nupkg = Join-Path $OrtDir "ort.dml.zip"
Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.ML.OnnxRuntime.DirectML/1.20.1" -OutFile $Nupkg
Expand-Archive -Path $Nupkg -DestinationPath $OrtDir -Force
Remove-Item $Nupkg -Force

$IncludeSrc = Join-Path $OrtDir "build\native\include"
$DllSrc = Join-Path $OrtDir "runtimes\win-x64\native\onnxruntime.dll"
$LibSrc = Join-Path $OrtDir "runtimes\win-x64\native\onnxruntime.lib"
if (Test-Path $IncludeSrc) {
    $TargetInc = Join-Path $OrtDir "include"
    New-Item -ItemType Directory -Force -Path $TargetInc | Out-Null
    Copy-Item "$IncludeSrc\*" $TargetInc -Force -Recurse
}
if (Test-Path $LibSrc) {
    $TargetLib = Join-Path $OrtDir "lib"
    New-Item -ItemType Directory -Force -Path $TargetLib | Out-Null
    Copy-Item $LibSrc (Join-Path $TargetLib "onnxruntime.lib") -Force
}
if (Test-Path $DllSrc) {
    Copy-Item $DllSrc (Join-Path $BuildDir "onnxruntime.dll") -Force
}

$RifeDest = Join-Path $ModelsDir "rife.onnx"
if (-not (Test-Path $RifeDest)) {
    Write-Host "[2/3] Downloading RIFE v4.25 Lite ONNX (MIT License)..."
    Invoke-WebRequest -Uri "https://huggingface.co/Gaurox/frameshift-models/resolve/main/rife/rife_v425_lite.onnx" -OutFile $RifeDest
} else {
    Write-Host "[2/3] Using existing $RifeDest"
}

Write-Host "[3/3] Done! Checking files:"
Write-Host ("  include/onnxruntime_c_api.h: " + (Test-Path (Join-Path $OrtDir "include\onnxruntime_c_api.h")))
Write-Host ("  lib/onnxruntime.lib:         " + (Test-Path (Join-Path $OrtDir "lib\onnxruntime.lib")))
Write-Host ("  build/onnxruntime.dll:       " + (Test-Path (Join-Path $BuildDir "onnxruntime.dll")))
Write-Host ("  build/models/rife.onnx:      " + (Test-Path $RifeDest))
