# Runs a disc image in headless Flycast and prints the Dreamcast's serial console.
#   port\dc\flycast.ps1 [seconds] [screenshot interval in seconds] [-Disc path] [-Renderer n]
# Screenshots go to build\dc\screens. Image: $env:RHDC_FLYCAST, else rhdc-flycast
# (port/dc/docker/flycast).
param([int]$Seconds = 60, [int]$ShotInterval = 0, [string]$Disc = "build/dc/rh-dc.cdi", [int]$Renderer = 0)

$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$image = $env:RHDC_FLYCAST
if (-not $image) { $image = "rhdc-flycast" }
docker run --rm --pull=never -e FLYCAST_REND=$Renderer -v "${repo}:/src" -w /src $image bash port/dc/run_flycast.sh $Disc.Replace("\", "/") $Seconds $ShotInterval
$code = $LASTEXITCODE
if ($code -eq 125) { Write-Host "Docker is not running, or there is no Flycast image: docker build -t rhdc-flycast port/dc/docker/flycast" } # the container did not start
exit $code
