[CmdletBinding()]
param([switch]$SkipMutants)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'Enter-PortableBuildEnvironment.ps1')
$outputDirectory = Join-Path $repoRoot '../builds/GalaxyXR-Driver/build/layer-routing-test'
New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null
$driverSource = Join-Path $repoRoot 'GalaxyXRDriver/src/Driver'
$source = Join-Path $repoRoot 'GalaxyXRDriver/tests/LayerRoutingTest.cpp'

function Read-Code([string]$path) {
    $text = Get-Content -Raw -LiteralPath $path
    # Remove comments and quoted strings before checking code tokens.
    return [regex]::Replace($text, '(?s)/\*.*?\*/|//[^\r\n]*|"(?:\\.|[^"\\])*"', ' ')
}
function Get-CodeFunction([string]$code, [string]$signature) {
    $start = $code.IndexOf($signature, [StringComparison]::Ordinal)
    if ($start -lt 0) { throw "Production function missing: $signature" }
    $open = $code.IndexOf('{', $start)
    $depth = 0
    for ($index = $open; $index -lt $code.Length; $index++) {
        if ($code[$index] -eq '{') { $depth++ }
        if ($code[$index] -eq '}') {
            $depth--
            if ($depth -eq 0) { return $code.Substring($open + 1, $index - $open - 1) }
        }
    }
    throw "Unbalanced production function: $signature"
}

# ---- source contracts: the old first-layer-only and size-key code must not return ----
$shim = Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/FrameComponentShim.cpp')
$submit = Get-CodeFunction $shim 'void DirectModeComponentShim::SubmitLayer('
if ($submit -notmatch 'ClassifyLayer\s*\(' -or $submit -match 'layersThisFrame\s*==\s*1') {
    throw 'SubmitLayer must route layers with ClassifyLayer, not by layer index.'
}
if ($submit -notmatch 'ZeroCopyV3::Get\(\)\.Invalidate') { throw 'SubmitLayer must invalidate the shadows of every submitted source.' }
$present = Get-CodeFunction $shim 'void DirectModeComponentShim::Present('
if ($present -notmatch 'fovealLayer') { throw 'Present must process the identified inset with the full view.' }
$destroy = Get-CodeFunction $shim 'void DirectModeComponentShim::DestroySwapTextureSet('
if ($destroy -notmatch 'swapSets\.Remove') { throw 'DestroySwapTextureSet must drop every handle of the set.' }
$destroyAll = Get-CodeFunction $shim 'void DirectModeComponentShim::DestroyAllSwapTextureSets('
if ($destroyAll -notmatch 'swapSets\.RemoveProcess\s*\(\s*unPid' -or $destroyAll -match 'EvictAll\s*\(') {
    throw 'DestroyAllSwapTextureSets must drop only the named process''s sets, not every cache.'
}
$activeSettings = Get-CodeFunction $shim 'bool DirectModeComponentShim::GetActiveSettings('
if ($activeSettings -notmatch 'settings\.remapActive\s*=\s*remapActive\s*\|\|\s*mapActive') {
    throw 'GetActiveSettings must publish whether the pass warps (the inset keeps the full-view source only then).'
}
if ($destroyAll -notmatch 'EvictTexture\s*\(\s*lastSyncTexture') {
    throw 'DestroyAllSwapTextureSets must still drop the cached sync texture (it belongs to no pid''s sets).'
}
$presentBody = Get-CodeFunction $shim 'void DirectModeComponentShim::Present('
$evictSync = $presentBody.IndexOf('EvictTexture(lastSyncTexture)')
$assignSync = $presentBody.IndexOf('lastSyncTexture = syncTexture;')
if ($evictSync -lt 0 -or $assignSync -lt 0 -or $evictSync -gt $assignSync -or $presentBody -notmatch 'lastSyncTexture\s*!=\s*syncTexture') {
    throw 'Present must evict the previous sync texture when the handle changes, before it is replaced.'
}
$create = Get-CodeFunction $shim 'void DirectModeComponentShim::CreateSwapTextureSet('
if ($create -notmatch 'swapSets\.Add\s*\(\s*unPid') { throw 'CreateSwapTextureSet must record the owning pid with each set.' }

$recon = Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/ReconLogger.cpp')
if ($recon -match 'AcquireRedirect(SRV)?\s*\(\s*(sd|td)\.Width') { throw 'Redirect sites must key by source identity, not by size.' }
if ([regex]::Matches($recon, 'ResolveSourceKey\s*\(').Count -lt 4) { throw 'All three redirect sites must resolve the source identity.' }
if ([regex]::Matches($recon, 'shadow->Release\(\)').Count -ne 2 -or $recon -notmatch 'substituted\[i\]\)\{\s*local\[i\]->Release\(\)') {
    throw 'Every zero-copy redirect (CopyResource, CopySubresourceRegion, SRV bind) must release the reference AcquireRedirect took, after the original call.'
}
$zeroCopySource = Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/ZeroCopy.cpp')
if ([regex]::Matches($zeroCopySource, '->AddRef\(\)').Count -lt 3) { throw 'ZeroCopy acquire paths must AddRef under zLock before returning a pointer.' }
$routing = Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/LayerRouting.h')
if ($routing -match 'predictionTolerance|PredictionMismatch') { throw 'The relative prediction time must not be a classification test.' }
$sceneBody = Get-CodeFunction (Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/FrameProcessor.cpp')) 'bool FrameProcessor::ProcessSceneLayer('
if ($sceneBody -notmatch 'ReleaseIdleViewCopies\s*\(\s*\)') { throw 'ProcessSceneLayer must free the per-eye full-view copies after their idle period.' }
$zeroCopyHeader = Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/ZeroCopy.h')
if ($zeroCopyHeader -match 'uint32_t\s+width\s*,\s*uint32_t\s+height') { throw 'ZeroCopy entry points must not take a size as the key.' }
$processor = Read-Code (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/FrameProcessor.cpp')
if ($processor -match 'layerCopyFrame|<<\s*32\)\s*\|\s*height') { throw 'Per-texture copy dedup and size keyed shadows must not return.' }
if ($processor -notmatch 'shaderHasViewMap') { throw 'The inset must be gated on a shader that declares the view mapping.' }

$shaderPath = Join-Path $repoRoot 'GalaxyXRDriver/DriverFiles/resources/shaders/d3d11/vrlink_layer_ps.hlsl'
$shader = Read-Code $shaderPath
$sample = Get-CodeFunction $shader 'float4 SampleWarped('
if ($sample -notmatch 'viewOriginU' -or $sample -notmatch 'viewScaleU') { throw 'SampleWarped must map the full-view uv into the layer texture.' }
foreach ($needle in @('float2 p = vuv - center;', 'vuv * (255.0 / 256.0)', '(overlayWarped > 0.5) ? nSrc : vuv', 'float2 gd = vuv - float2(gazeU, gazeV);')) {
    if ($shader.IndexOf($needle, [StringComparison]::Ordinal) -lt 0) { throw "Shader position effect must use the full-view uv: $needle" }
}
if ([regex]::Matches($shader, [regex]::Escape('texelSize * float2(viewScaleU, viewScaleV) / boundsSize')).Count -ne 2) {
    throw 'CAS and FXAA neighbour taps must both scale a texel into full-view uv.'
}
$bare = [regex]::Matches($shader, '\buv\b') | ForEach-Object { $_ }
# the vertex input parameter and the vuv definition are the only legitimate uses
if ($bare.Count -ne 2) { throw "Shader reads the layer uv outside the vuv definition ($($bare.Count) uses, expected 2)." }
foreach ($path in @($shaderPath, (Join-Path $repoRoot 'GalaxyXRDriver/src/Driver/FrameProcessor.cpp'))) {
    if ((Get-Content -Raw -LiteralPath $path) -notmatch 'viewScaleV') { throw "View mapping fields missing in $path" }
}
Write-Host 'Layer routing source contracts passed.'

function Invoke-Test([string]$label, [string]$includeDirectory) {
    $directory = Join-Path $outputDirectory $label
    New-Item -ItemType Directory -Path $directory -Force | Out-Null
    $executable = Join-Path $directory 'LayerRoutingTest.exe'
    $objectFile = Join-Path $directory 'LayerRoutingTest.obj'
    & cl.exe /nologo /std:c++17 /EHsc /O2 /MT "/I$includeDirectory" $source "/Fo$objectFile" "/Fe$executable" | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "LayerRouting test compilation failed ($label): $LASTEXITCODE" }
    # stderr carries the FAIL lines; do not let them become terminating errors
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $output = & $executable 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $previous
    return [pscustomobject]@{ Code = $code; Output = ($output -join "`n") }
}

$real = Invoke-Test 'production' $driverSource
Write-Host $real.Output
if ($real.Code -ne 0) { throw "LayerRouting tests failed: $($real.Code)" }

if (-not $SkipMutants) {
    # The tests must fail when the old logic comes back. Each mutant is a copy of
    # the production header with the old rule restored; a missing anchor or a
    # surviving mutant fails the run.
    $header = Get-Content -Raw -LiteralPath (Join-Path $driverSource 'LayerRouting.h')
    $mutants = @(
        @{ Name = 'first-layer-only'
           Anchor = 'if(!frame.haveFull){ return reject(RejectReason::NoFullLayer); }'
           Replacement = 'return reject(RejectReason::NoFullLayer);' },
        @{ Name = 'size-key'
           Anchor = "`treturn sharedHandle;"
           Replacement = "`treturn sharedHandle ? ((1536ull << 32) | 1536ull) : 0;" }
    )
    foreach ($mutant in $mutants) {
        if ([regex]::Matches($header, [regex]::Escape($mutant.Anchor)).Count -ne 1) {
            throw "Mutation anchor for '$($mutant.Name)' is missing or ambiguous in LayerRouting.h; update the runner."
        }
        $mutantDirectory = Join-Path $outputDirectory ("mutant-" + $mutant.Name)
        New-Item -ItemType Directory -Path $mutantDirectory -Force | Out-Null
        [IO.File]::WriteAllText((Join-Path $mutantDirectory 'LayerRouting.h'), $header.Replace($mutant.Anchor, $mutant.Replacement), [Text.UTF8Encoding]::new($false))
        $result = Invoke-Test ("mutant-" + $mutant.Name + '/bin') $mutantDirectory
        $failed = ([regex]::Matches($result.Output, 'FAIL:')).Count
        if ($result.Code -eq 0 -or $failed -eq 0) { throw "Mutant '$($mutant.Name)' survived: the tests did not notice the old logic." }
        Write-Host "Mutant '$($mutant.Name)' rejected ($failed failing checks)."
    }
}
Write-Host "Artifacts: $outputDirectory"
