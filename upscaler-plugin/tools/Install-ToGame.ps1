# Puts the freshly built plugin into a game folder for a test, keeping the original safe.
#   Install-ToGame.ps1 -GameDir "<game folder>"            install
#   Install-ToGame.ps1 -GameDir "<game folder>" -Restore   put the original back
param(
    [Parameter(Mandatory)] [string]$GameDir,
    [switch]$Restore
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$backup = Join-Path $GameDir 'reframework\upscaler-plugin-backup'
$plugin = Join-Path $GameDir 'PDPerfPlugin.dll'

# The plugin, plus the vendor files it can use. nvngx_dlss.dll is the user's own and is left alone.
$files = [ordered]@{
    'PDPerfPlugin.dll'                 = Join-Path $root 'build\Release\PDPerfPlugin.dll'
    'libxess.dll'                      = Join-Path $root 'deps\xess\bin\libxess.dll'
    'amd_fidelityfx_loader_dx12.dll'   = Join-Path $root 'deps\fsr\Kits\FidelityFX\signedbin\amd_fidelityfx_loader_dx12.dll'
    'amd_fidelityfx_upscaler_dx12.dll' = Join-Path $root 'deps\fsr\Kits\FidelityFX\signedbin\amd_fidelityfx_upscaler_dx12.dll'
}

if (-not (Test-Path -LiteralPath (Join-Path $GameDir 'reframework'))) { throw "No reframework folder in: $GameDir" }

$exe = Get-ChildItem -LiteralPath $GameDir -Filter *.exe | Select-Object -First 1
if ($exe -and (Get-Process -Name $exe.BaseName -ErrorAction SilentlyContinue)) { throw 'The game is running. Close it first.' }

if ($Restore) {
    if (-not (Test-Path -LiteralPath $backup)) { throw 'No backup folder: nothing was installed by this script.' }

    foreach ($name in $files.Keys) {
        $target = Join-Path $GameDir $name
        $saved = Join-Path $backup $name

        if (Test-Path -LiteralPath $saved) {
            Copy-Item -LiteralPath $saved -Destination $target -Force
            "restored  $name"
        } elseif (Test-Path -LiteralPath $target) {
            # Was not there before the install.
            Remove-Item -LiteralPath $target -Force
            "removed   $name"
        }
    }

    Remove-Item -LiteralPath $backup -Recurse -Force
    return
}

foreach ($source in $files.Values) {
    if (-not (Test-Path -LiteralPath $source)) { throw "Missing: $source" }
}

# Back up only once, so a second install never overwrites the real originals with our own files.
if (-not (Test-Path -LiteralPath $backup)) {
    New-Item -ItemType Directory -Force -Path $backup | Out-Null

    foreach ($name in $files.Keys) {
        $target = Join-Path $GameDir $name
        if (Test-Path -LiteralPath $target) { Copy-Item -LiteralPath $target -Destination (Join-Path $backup $name) }
    }
}

foreach ($name in $files.Keys) {
    Copy-Item -LiteralPath $files[$name] -Destination (Join-Path $GameDir $name) -Force
    $same = (Get-FileHash -LiteralPath $files[$name]).Hash -eq (Get-FileHash -LiteralPath (Join-Path $GameDir $name)).Hash
    "installed $name" + $(if ($same) { '' } else { '  (COPY DOES NOT MATCH)' })
}

"Originals are in: $backup"
