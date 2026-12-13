$ErrorActionPreference = 'Stop'
$base = 'http://127.0.0.1:8081'

function Send-ClinicPost($path, $data) {
    Invoke-RestMethod -Uri "$base$path" -Method Post `
        -ContentType 'application/json' -Body ($data | ConvertTo-Json -Compress)
}

$doctor = Send-ClinicPost '/doctors' @{ name = 'Dr Demo' }
$anna = Send-ClinicPost '/patients' @{ name = 'Anna' }
$max = Send-ClinicPost '/patients' @{ name = 'Max' }
$start = (Get-Date).AddDays(1).ToString('yyyy-MM-dd') + 'T10:30'
$slot = Send-ClinicPost '/slots' @{ doctor_id = $doctor.id; start = $start }
$available = Invoke-RestMethod "$base/doctors/$($doctor.id)/available-slots"
if (@($available).Count -ne 1 -or $available[0].id -ne $slot.id) { throw 'Expected one free slot' }
Write-Host "1. Free slot: $($slot.id), $start"

$first = Send-ClinicPost '/appointments' @{ slot_id = $slot.id; patient_id = $anna.id }
Write-Host "2. Anna booked the slot: appointment $($first.id)"
try {
    $null = Send-ClinicPost '/appointments' @{ slot_id = $slot.id; patient_id = $max.id }
    throw 'Expected 409 for double booking'
} catch {
    if (-not $_.Exception.Response -or [int]$_.Exception.Response.StatusCode -ne 409) { throw }
    Write-Host '3. Duplicate booking rejected: HTTP 409'
}

$queuePath = "/slots/$($slot.id)/waitlist"
$null = Send-ClinicPost $queuePath @{ patient_id = $max.id }
$cancelled = Send-ClinicPost "/appointments/$($first.id)/cancel" @{}
$queue = Invoke-RestMethod "$base$queuePath"
if ($cancelled.status -ne 'cancelled' -or $queue.offered_to -ne $max.id) { throw 'Expected a waitlist offer' }
Write-Host "4. Anna cancelled. The server offered this slot to Max (patient $($queue.offered_to))"

$last = Send-ClinicPost '/appointments' @{ slot_id = $slot.id; patient_id = $max.id }
Write-Host "5. Max accepted: appointment $($last.id)"
Write-Host "6. Restart the server and open $base/appointments/$($last.id) to check persistence"
