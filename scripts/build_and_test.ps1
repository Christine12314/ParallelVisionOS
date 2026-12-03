param([ValidateSet('Debug', 'Release')][string]$Configuration = 'Release')
$ErrorActionPreference = 'Stop'
$taskRoot = Split-Path -Parent $PSScriptRoot
Push-Location -LiteralPath $taskRoot
try {
    New-Item -ItemType Directory -Path build -Force | Out-Null
    $storageSources = @('src/fs/filesystem.cpp', 'src/fs/disk.cpp', 'src/fs/sha256.cpp')
    $compilerFlags = @('-std=c++17', '-Wall', '-Wextra', '-Wpedantic', '-Wconversion', '-Wshadow', '-Iinclude', '-Isrc/fs', '-pthread')
    if ($Configuration -eq 'Release') { $compilerFlags += @('-O2', '-DNDEBUG') }
    else { $compilerFlags += @('-O0', '-g') }
    foreach ($storageTool in @('mkfs', 'fsctl')) {
        & g++ @compilerFlags @storageSources "src/fs/$storageTool.cpp" -o "build/$storageTool.exe" '-lshell32'
        if ($LASTEXITCODE -ne 0) { throw "Compilation failed: $storageTool" }
    }
    & g++ @compilerFlags '-DOSLAB_FS_TESTING' @storageSources tests/fs_tests.cpp -o build/fs_tests.exe
    if ($LASTEXITCODE -ne 0) { throw 'Compilation failed: fs_tests' }
    & ./build/fs_tests.exe
    if ($LASTEXITCODE -ne 0) { throw 'Storage acceptance tests failed' }
} finally { Pop-Location }
