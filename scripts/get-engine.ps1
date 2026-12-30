# Installs the AI engine (the official llama.cpp build b13726) into the engine folder.
# With -Media: the engine for images and videos (the official stable-diffusion.cpp build master-1352-400a530) into the
# engine-media folder.
#
#   scripts\get-engine.cmd                     picks the build for this computer
#   scripts\get-engine.cmd -Backend vulkan     cuda (NVIDIA), vulkan (AMD, Intel), or cpu
#   scripts\get-engine.cmd -Media              the same for images and videos, also with -Backend
#   scripts\get-engine.cmd -Archives D:\files  uses archives that were downloaded before, for a computer without internet
#
# Every archive is checked against the SHA-256 that GitHub publishes for the release.
param(
    [switch]$Media,
    [ValidateSet('auto', 'cuda', 'vulkan', 'cpu')][string]$Backend = 'auto',
    [string]$Target = (Join-Path $PSScriptRoot $(if ($Media) { '..\engine-media' } else { '..\engine' })),
    [string]$Archives = ''
)
$ErrorActionPreference = 'Stop'
if ($Media) {
    $engine = 'stable-diffusion.cpp'
    $build = 'master-1352-400a530'   # must equal HP_MEDIA_ENGINE_BUILD in src/engine_build.h
    $url = "https://github.com/leejet/stable-diffusion.cpp/releases/download/$build"
    $main = 'stable-diffusion'
    $driver = 528                    # CUDA 12
    $sets = @{
        cuda   = @(@('sd-master-400a530-bin-win-cuda12-x64.zip', '5418d1f04722f90dcbe6355371769899b677ada42e02af088ad62c6f86093b54'),
                   @('cudart-sd-bin-win-cu12-x64.zip', 'fe20366827d357c00797eebb58244dddab7fd9a348d70090c3871004c320f38d'))
        vulkan = @(, @('sd-master-400a530-bin-win-vulkan-x64.zip', '8deed846e8ca3d3aff009f64bbde37b23719b9484e8fd091382640bfecce694a'))
        cpu    = @(, @('sd-master-400a530-bin-win-cpu-x64.zip', '3e33a8c40f7527dcf2a9e0942f44df200529badc1ba7e747c3bc023dcd7e4be0'))
    }
} else {
    $engine = 'llama.cpp'
    $build = 'b13726'                # must equal HP_ENGINE_BUILD in src/engine_build.h
    $url = "https://github.com/ggml-org/llama.cpp/releases/download/$build"
    $main = 'llama'
    $driver = 580                    # CUDA 13
    $sets = @{
        cuda   = @(@("llama-$build-bin-win-cuda-13.5-x64.zip", '53ba2b7007548257db504f77aee87a958fc6b5ac6f8daa95fac4450351d2bda1'),
                   @('cudart-llama-bin-win-cuda-13.5-x64.zip', 'c2bf4cc202bfbaaa7a0b75f5082457c3811326947bb216059b72839d844e9cba'))
        vulkan = @(, @("llama-$build-bin-win-vulkan-x64.zip", 'a8850b42cdcea9f407c748c1dad116472f9f862d83491ec6a60a15cc4ca5cac5'))
        cpu    = @(, @("llama-$build-bin-win-cpu-x64.zip", 'a4e5669eb5e6e91cd7d7b234c4a8a6d061746fd385f59ed28f0815ae32133a08'))
    }
}

if ($Backend -eq 'auto') {
    $gpus = @(Get-CimInstance Win32_VideoController | ForEach-Object { $_.Name })
    # CUDA needs a card of the RTX 20 series or newer (compute capability 7.5) and a driver that is new enough
    $smi = "$env:SystemRoot\System32\nvidia-smi.exe"
    $new = (Test-Path $smi) -and @(& $smi --query-gpu=compute_cap,driver_version --format=csv,noheader | Where-Object {
        $_ -match '^\s*(\d+)\.(\d+)\s*,\s*(\d+)' -and ([int]$Matches[1] * 10 + [int]$Matches[2]) -ge 75 -and [int]$Matches[3] -ge $driver })
    if ($gpus -match 'NVIDIA' -and $new) { $Backend = 'cuda' }
    elseif ($gpus -match 'NVIDIA|AMD|Radeon|Intel') {
        $Backend = 'vulkan'
        if ($gpus -match 'NVIDIA') { Write-Host "The faster CUDA build needs an RTX 20 series card or newer and NVIDIA driver $driver or newer. If you have such a card, update its driver and run this again." }
    }
    else { $Backend = 'cpu' }
}
if ([string]::IsNullOrWhiteSpace($Target)) { throw 'Choose a dedicated engine directory.' }
$Target = [IO.Path]::GetFullPath($Target).TrimEnd('\', '/')
if (-not $Target -or $Target -eq [IO.Path]::GetPathRoot($Target).TrimEnd('\', '/')) {
    throw 'A drive root cannot be an engine directory.'
}
if (Test-Path -LiteralPath $Target) {
    $folder = Get-Item -LiteralPath $Target -Force
    if (-not $folder.PSIsContainer -or ($folder.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Choose a dedicated engine directory without a link or junction.'
    }
    $manifest = Get-Item -LiteralPath "$Target\hephaestus-engine.json" -Force -ErrorAction SilentlyContinue
    if ((Get-ChildItem -LiteralPath $Target -Force | Select-Object -First 1) -and
        (-not $manifest -or $manifest.PSIsContainer -or ($manifest.Attributes -band [IO.FileAttributes]::ReparsePoint))) {
        throw "The target contains other files. Choose a dedicated engine directory: $Target"
    }
}
$tag = [Guid]::NewGuid().ToString('N')
$work = "$Target.new.$tag"
Write-Host "Installing $engine $build ($Backend) into $Target"
$old = "$Target.previous.$tag"
$busy = 'A program still uses the engine. Stop Hephaestus, then run this again. The installed engine was not changed.'
# A virus scanner can hold a file for some seconds, and then its folder cannot be moved.
function Move-Folder($From, $To) {
    for ($try = 1; ; $try++) {
        try { [IO.Directory]::Move($From, $To); return } catch { if ($try -eq 40) { throw } }
        Start-Sleep -Milliseconds 250
    }
}
# Never clear an existing target or assume that a neighbouring .old or .new directory belongs to us.
$null = New-Item -ItemType Directory -Path $work

foreach ($item in $sets[$Backend]) {
    $name, $sha = $item
    if ($Archives) { $zip = Join-Path $Archives $name }
    else {
        $zip = Join-Path $work $name
        & "$env:SystemRoot\System32\curl.exe" --fail --location --retry 5 --retry-all-errors --progress-bar --output $zip "$url/$name"
        if ($LASTEXITCODE -ne 0) { throw "Could not download $name" }
    }
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $zip).Hash -ne $sha) { throw "$name is damaged or not the expected file. Nothing was installed." }
    $all = Join-Path $work 'all'
    $null = New-Item -ItemType Directory -Force $all
    & "$env:SystemRoot\System32\tar.exe" -xf $zip -C $all
    if ($LASTEXITCODE -ne 0) { throw "Could not unpack $name" }
    # only the libraries: the programs in the archive are not used
    Get-ChildItem -LiteralPath $all -Recurse -File | Where-Object { $_.Name -match "^($main|ggml(-(?!rpc).*)?|libomp.*|cu.*)\.dll`$" } | Move-Item -Destination $work
    Remove-Item -LiteralPath $all -Recurse -Force
    if (-not $Archives) { Remove-Item -LiteralPath $zip }
}
foreach ($f in "$main.dll", 'ggml.dll', 'ggml-base.dll') { if (-not (Test-Path -LiteralPath "$work\$f")) { throw "$f was not in the archive" } }
Copy-Item (Join-Path $PSScriptRoot "..\third_party\$engine\LICENSE") "$work\LICENSE-$engine"
# read by hp_engine_open, which refuses any other build
[IO.File]::WriteAllText("$work\hephaestus-engine.json", "{`"build`": `"$build`", `"backend`": `"$Backend`"}`n")
# Keep the previous installation intact, including files we did not install.
$saved = $false
if (Test-Path -LiteralPath $Target) {
    try { Move-Folder $Target $old; $saved = $true } catch { throw $busy }
    Write-Host "Previous folder saved in $old"
}
try { Move-Folder $work $Target } catch {
    if ($saved -and -not (Test-Path -LiteralPath $Target)) { Move-Folder $old $Target }
    throw "Another program holds a file in $work, for example a virus scanner. Run this again in a minute. The installed engine was not changed."
}
Write-Host ("Done, {0:N0} MB." -f ((Get-ChildItem -LiteralPath $Target | Measure-Object Length -Sum).Sum / 1MB))
# The archives of stable-diffusion.cpp do not contain these parts of Windows programs, and many computers have them already.
if ($Media) {
    $missing = @('vcomp140.dll', 'msvcp140.dll', 'vcruntime140_1.dll' | Where-Object { -not (Test-Path "$env:SystemRoot\System32\$_") })
    if ($missing) {
        Write-Warning ("This engine also needs the Microsoft Visual C++ Redistributable, and $($missing -join ', ') is missing on this computer. " +
            'Install https://aka.ms/vs/17/release/vc_redist.x64.exe, or images and videos will not work.')
    }
}
