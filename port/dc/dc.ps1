# Runs a command in the Dreamcast toolchain container, with the repository mounted at /src.
#   port\dc\dc.ps1                      make -f port/dc/Makefile cdi
#   port\dc\dc.ps1 make -f port/dc/Makefile -j16 elf
#   port\dc\dc.ps1 bash
# Image: $env:RHDC_IMAGE, else rhdc-toolchain (port/dc/docker/toolchain)
param([Parameter(ValueFromRemainingArguments = $true)] [string[]] $Command)

$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $Command) { $Command = @("make", "-f", "port/dc/Makefile", "-j16", "cdi") }
$inner = "source /opt/toolchains/dc/kos/environ.sh && " + ($Command -join " ")

$image = $env:RHDC_IMAGE
if (-not $image) { $image = "rhdc-toolchain" }
[string[]] $tty = if ([Console]::IsInputRedirected) { @() } else { "-it" }
docker run --rm --pull=never @tty -v "${repo}:/src" -w /src $image bash -c $inner
$code = $LASTEXITCODE
if ($code -eq 125) { Write-Host "Docker is not running, or there is no toolchain image: docker build -t rhdc-toolchain port/dc/docker/toolchain" } # the container did not start
exit $code
