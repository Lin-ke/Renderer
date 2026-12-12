param(
    [Parameter(Mandatory)][string] $Bistro,
    [Parameter(Mandatory)][string] $EngineCli
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$Bistro = (Resolve-Path -LiteralPath $Bistro).Path
$EngineCli = (Resolve-Path -LiteralPath $EngineCli).Path
$output = Join-Path $repo ('build/test-results/remote-capture-' + [guid]::NewGuid())
$null = New-Item -ItemType Directory -Path $output

$previous = $env:RENDERER_REMOTE_INSPECTOR
try {
    $env:RENDERER_REMOTE_INSPECTOR = '1'
    $sample = Start-Process -FilePath $Bistro -WorkingDirectory $repo -WindowStyle Hidden -PassThru `
        -ArgumentList 'exterior', '--aa', 'taa', '--benchmark', '2500', '--benchmark-lite' `
        -RedirectStandardOutput (Join-Path $output 'bistro.log') -RedirectStandardError (Join-Path $output 'bistro-error.log')
} finally {
    $env:RENDERER_REMOTE_INSPECTOR = $previous
}

try {
    $deadline = [DateTime]::UtcNow.AddSeconds(45)
    do {
        if ($sample.HasExited -or [DateTime]::UtcNow -gt $deadline) { throw "Bistro failed to start. See $output" }
        $null = & { $ErrorActionPreference = 'Continue'; & $EngineCli $sample.Id list 2>$null }
        if ($LASTEXITCODE -eq 0) { break }
        Start-Sleep -Milliseconds 200
    } while ($true)

    $screenshot = Join-Path $output 'live.png'
    & $EngineCli $sample.Id capture $screenshot
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $screenshot)) { throw 'Live capture failed' }

    $baseline = & $EngineCli $sample.Id get render.hdr_sharpening | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0 -or !$baseline.result.'render.hdr_sharpening') { throw 'Unexpected initial sharpening setting' }

    & $EngineCli $sample.Id compare render.hdr_sharpening $output --warmup 8 --frames 12
    if ($LASTEXITCODE -ne 0) { throw 'Live comparison failed' }
    $report = Get-Content (Join-Path $output 'report.json') -Raw | ConvertFrom-Json
    if ($report.measured_frames -ne 12 -or $report.warmup_frames -ne 8 -or $report.different_pixels -le 0 -or
        $report.off.cpu_device_ms.mean -le 0 -or $report.on.gpu_ms.mean -le 0 -or
        $report.on.first_frame_id - $report.off.last_frame_id -ne 9) { throw 'Unexpected comparison results' }
    foreach ($name in 'off.png', 'on.png', 'diff.png') {
        if (!(Test-Path -LiteralPath (Join-Path $output $name))) { throw "Missing $name" }
    }

    $quick = Join-Path $output 'no-warmup'
    & $EngineCli $sample.Id compare render.hdr_sharpening $quick --warmup 0 --frames 1 --tolerance 255
    if ($LASTEXITCODE -ne 0) { throw 'Comparison without warmup failed' }
    $quick_report = Get-Content (Join-Path $quick 'report.json') -Raw | ConvertFrom-Json
    if ($quick_report.on.first_frame_id - $quick_report.off.last_frame_id -ne 1 -or
        $quick_report.different_pixels -ne 0 -or $quick_report.max_channel_delta -le 0) { throw 'Unexpected tolerance results' }

    $restored = & $EngineCli $sample.Id get render.hdr_sharpening | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0 -or !$restored.result.'render.hdr_sharpening') { throw 'Sharpening setting was not restored' }
    Write-Output "Remote render capture passed. Results saved to $output"
} finally {
    if (!$sample.HasExited) { Stop-Process -InputObject $sample }
}
