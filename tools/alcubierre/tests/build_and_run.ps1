# Builds and runs the acceptance tests for code/ship/alcubierre_metric.h.
$ErrorActionPreference = 'Stop'
$repo = Resolve-Path (Join-Path $PSScriptRoot '..\..\..')
$out = Join-Path $repo 'build\alcubierre-verify'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$env:PATH = 'C:\msys64\ucrt64\bin;' + $env:PATH
$exe = Join-Path $out 'test_metric.exe'
& 'C:\msys64\ucrt64\bin\g++.exe' -O2 -std=c++17 -Wall -Wextra -I (Join-Path $repo 'code') -o $exe (Join-Path $PSScriptRoot 'test_metric.cpp')
if ($LASTEXITCODE -ne 0) { throw "g++ failed: $LASTEXITCODE" }
& $exe | Tee-Object -FilePath (Join-Path $out 'test_metric.log')
exit $LASTEXITCODE
