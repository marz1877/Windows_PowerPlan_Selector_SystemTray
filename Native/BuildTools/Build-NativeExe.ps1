# Builds PowerSelector.exe from Native\PowerSelector.cpp with the MSVC toolchain that ships with
# Visual Studio. No project file: one cl.exe invocation, static CRT, so the .exe runs anywhere.
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$source = Join-Path $root 'Native\PowerSelector.cpp'
$output = Join-Path $root 'PowerSelector.exe'

$vcvars = 'D:\2 Apps\Windows\4.B.2 Computer\VisualStudio18CE\VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $vcvars)) {
    throw "vcvars64.bat not found at $vcvars. Point this script at your Visual Studio install."
}

$batch = Join-Path $env:TEMP ('build-powerselector-' + [guid]::NewGuid().ToString('N') + '.bat')
$object = Join-Path $env:TEMP ('PowerSelector-' + [guid]::NewGuid().ToString('N') + '.obj')
$lines = @(
    '@echo off',
    ('call "{0}" >nul' -f $vcvars),
    ('cl.exe /nologo /O2 /MT /EHsc /W4 /DNDEBUG /DWIN32_LEAN_AND_MEAN /utf-8 "{0}" /Fo:"{2}" /Fe:"{1}" /link /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF' -f $source, $output, $object)
)
Set-Content -LiteralPath $batch -Value $lines -Encoding ASCII

try {
    & cmd.exe /c "`"$batch`""
    if ($LASTEXITCODE -ne 0) { throw "cl.exe failed with exit code $LASTEXITCODE" }
} finally {
    Remove-Item -LiteralPath $batch, $object -Force -ErrorAction SilentlyContinue
}

$file = Get-Item -LiteralPath $output
"built: {0} ({1:N0} bytes)" -f $file.FullName, $file.Length
