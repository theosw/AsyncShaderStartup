param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$buildDir = Join-Path $root 'build'

$cmakeArgs = @(
    '-S', $root,
    '-B', $buildDir,
    '-G', 'Visual Studio 17 2022',
    '-A', 'x64',
    '-DASS_BUILD_TESTS=ON'
)

Write-Host "Configuring AsyncShaderStartup ($Config)..."
& cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)" }

Write-Host "Building AsyncShaderStartup ($Config)..."
& cmake --build $buildDir --config $Config --parallel
if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)" }

if (-not $SkipTests) {
    Write-Host "Running CTest suite ($Config)..."
    & ctest --test-dir $buildDir -C $Config --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "Tests failed ($LASTEXITCODE)" }
}

$dll = Join-Path $buildDir "$Config\AsyncShaderStartup.dll"
if (Test-Path -LiteralPath $dll) {
    Get-Item -LiteralPath $dll | Select-Object Name, Length, LastWriteTime
    $hash = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash
    Write-Host "SHA-256: $hash"
}
