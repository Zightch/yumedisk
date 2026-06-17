param(
    [Parameter(Mandatory = $true)][string]$MergedTracePath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$events = foreach ($line in [System.IO.File]::ReadLines($MergedTracePath)) {
    if ([string]::IsNullOrWhiteSpace($line)) {
        continue
    }
    $line | ConvertFrom-Json
}

if (-not $events) {
    throw "merged trace is empty"
}

$heartbeatQueueEvents = $events | Where-Object {
    $_.event -eq "queue_entered" -and ($_.op_code -eq 18 -or $_.op_code -eq 33)
}
if (-not $heartbeatQueueEvents) {
    throw "no heartbeat queue_entered events were captured"
}
if ($heartbeatQueueEvents | Where-Object { $_.queue -ne "urgent" }) {
    throw "heartbeat queue_entered events must stay in urgent queue"
}

$controlResponseQueueEvents = $events | Where-Object {
    $_.event -eq "queue_entered" -and
    $_.flags -eq 1 -and
    ($_.op_code -eq 1 -or $_.op_code -eq 2 -or $_.op_code -eq 3 -or $_.op_code -eq 4 -or $_.op_code -eq 18 -or $_.op_code -eq 33)
}
if ($controlResponseQueueEvents | Where-Object { $_.queue -ne "urgent" }) {
    throw "control responses must stay in urgent queue"
}

$businessQueueEvents = $events | Where-Object {
    $_.event -eq "queue_entered" -and ($_.op_code -eq 16 -or $_.op_code -eq 17)
}
if (-not $businessQueueEvents) {
    throw "no business queue_entered events were captured"
}
if ($businessQueueEvents | Where-Object { $_.queue -ne "normal" }) {
    throw "read/write queue_entered events must stay in normal queue"
}

$closeQueueEvents = $events | Where-Object {
    $_.event -eq "queue_entered" -and $_.op_code -eq 5
}
if ($closeQueueEvents | Where-Object { $_.queue -ne "urgent" }) {
    throw "session close notices must stay in urgent queue"
}

$clientResponses = $events | Where-Object { $_.event -eq "response_received_by_client" }
if (-not $clientResponses) {
    throw "no client response receipt events were captured"
}
