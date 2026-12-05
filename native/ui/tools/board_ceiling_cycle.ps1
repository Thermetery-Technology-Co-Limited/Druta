param(
    [Parameter(Mandatory)][string]$CycleExe,
    [Parameter(Mandatory)][string]$CoreDll,
    [Parameter(Mandatory)][string]$Slot,
    [Parameter(Mandatory)][string]$Uuid,
    [Parameter(Mandatory)][string]$ReportPath,
    [ValidateSet("BoardCeiling","FirmwareFeedback")][string]$Mode="BoardCeiling"
)
$ErrorActionPreference = 'Stop'
$runner = (Get-Item -LiteralPath $CycleExe).FullName
$core = (Get-Item -LiteralPath $CoreDll).FullName
$path = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ReportPath)
# Reserve a new evidence file before preparing a receipt or changing the adapter.
$file = [IO.File]::Open($path, 'CreateNew', 'Write', 'Read')
$file.Close()
$report = [ordered]@{slot=$Slot; uuid=$Uuid; ok=$false; delta_mw=5000}
$prepareAction = '--prepare-plus-five'
if ($Mode -eq 'FirmwareFeedback') {
    $prepareAction = '--prepare-feedback-upper-minus-one'
    $report.Remove('delta_mw')
    $report.schema = 'druta.firmware-feedback-cycle.v1'
    $report.route = 'firmware_default'
    $report.helper_sha256 = (Get-FileHash -LiteralPath $runner -Algorithm SHA256).Hash.ToLowerInvariant()
}
function Save-Report {
    [IO.File]::WriteAllText($path, ($report | ConvertTo-Json -Depth 10))
}
function Read-Phase([string]$phase, [string]$receipt) {
    $output = & $runner $phase $core $receipt
    $value = $output | ConvertFrom-Json
    $report[$phase.TrimStart('-')] = $value
    if ($LASTEXITCODE -ne 0 -or !$value.ok) { throw "$phase failed / $($value.error)" }
}
Save-Report
try {
    $output = & $runner $prepareAction $core $Slot $Uuid
    $prepared = $output | ConvertFrom-Json
    $report.prepare = $prepared
    Save-Report
    if ($LASTEXITCODE -ne 0 -or !$prepared.ok -or $prepared.receipt -notmatch '^[0-9a-f]{32}$') {
        throw "Preparation failed / $($prepared.error)"
    }
    # The creating backend has closed and its process has exited. The production
    # helper also independently waits for that PID before opening the adapter.
    try {
        & $runner --weight-helper $prepared.receipt apply $prepared.pid $core
        $report.apply_exit = $LASTEXITCODE
        # Preserve the Apply outcome before Undo replaces the journal's phase/message.
        $journalPath = Join-Path $env:LOCALAPPDATA ('Druta/power-weights/receipt-' + $prepared.receipt + '.json')
        $savedJournal = [IO.Path]::ChangeExtension($path, 'apply-journal.json')
        [IO.File]::Copy($journalPath, $savedJournal, $false)
        $report.apply_journal = $savedJournal
        $report.apply_journal_sha256 = (Get-FileHash -LiteralPath $savedJournal -Algorithm SHA256).Hash.ToLowerInvariant()
        Save-Report
        # This fresh-process read is useful even when the helper reported failure.
        Read-Phase '--active' $prepared.receipt
        if ($report.apply_exit -ne 0) { throw 'Apply failed; inspect the preserved Apply journal' }
    } finally {
        # Run Undo even if Apply or independent active evidence collection failed.
        & $runner --weight-helper $prepared.receipt remove $prepared.pid $core
        $report.undo_exit = $LASTEXITCODE
        if ($report.undo_exit -ne 0) { throw "Undo failed; recover saved receipt $($prepared.receipt)" }
        Read-Phase '--restored' $prepared.receipt
    }
    $report.ok = $true
} catch {
    $report.error = $_.Exception.Message
} finally {
    Save-Report
}
$report | ConvertTo-Json -Depth 10
if (!$report.ok) { exit 1 }
