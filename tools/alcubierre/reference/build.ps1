param(
	[string]$Out = (Join-Path $PSScriptRoot '..\..\..\build\alcubierre-reference'),
	[switch]$NoRun
)

$ErrorActionPreference = 'Stop'
$gpp = 'C:\msys64\ucrt64\bin\g++.exe'
$src = Join-Path $PSScriptRoot 'alcubierre_reference.cpp'
$exeDir = Join-Path $PSScriptRoot '..\..\..\build\alcubierre-reference-bin'
New-Item -ItemType Directory -Force -Path $exeDir | Out-Null
$exe = Join-Path $exeDir 'alcubierre_reference.exe'

$env:PATH = 'C:\msys64\ucrt64\bin;' + $env:PATH
& $gpp -O2 -std=c++17 -fopenmp -Wall -Wextra -o $exe $src
if ($LASTEXITCODE -ne 0) { throw "g++ failed with exit code $LASTEXITCODE" }

# Static metric buffer reference (MODEL.md section 13); run build/alcubierre-reference-bin/buffer_reference.exe
& $gpp -O2 -std=c++17 -Wall -Wextra -o (Join-Path $exeDir 'buffer_reference.exe') (Join-Path $PSScriptRoot 'buffer_reference.cpp')
if ($LASTEXITCODE -ne 0) { throw "g++ (buffer_reference) failed with exit code $LASTEXITCODE" }

if (-not $NoRun) {
	New-Item -ItemType Directory -Force -Path $Out | Out-Null
	& $exe --out $Out
	if ($LASTEXITCODE -ne 0) { throw "reference solver failed with exit code $LASTEXITCODE" }
	python (Join-Path $PSScriptRoot 'make_images.py') $Out
}
