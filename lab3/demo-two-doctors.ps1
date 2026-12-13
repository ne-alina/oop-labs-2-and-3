$ErrorActionPreference = 'Stop'
$base = 'http://127.0.0.1:8081'

function Send-ClinicPost($path, $data) {
    Invoke-RestMethod -Uri "$base$path" -Method Post `
        -ContentType 'application/json' -Body ($data | ConvertTo-Json -Compress) -TimeoutSec 5
}

$doctor1 = Send-ClinicPost '/doctors' @{ name = 'Dr First' }
$doctor2 = Send-ClinicPost '/doctors' @{ name = 'Dr Second' }
$patient = Send-ClinicPost '/patients' @{ name = 'Nina' }
$start = (Get-Date).AddDays(1).ToString('yyyy-MM-dd') + 'T11:00'
$slot1 = Send-ClinicPost '/slots' @{ doctor_id = $doctor1.id; start = $start }
$slot2 = Send-ClinicPost '/slots' @{ doctor_id = $doctor2.id; start = $start }
Write-Host "1. Two doctors have slots at the same time: $start"

$visit = Send-ClinicPost '/appointments' @{ slot_id = $slot1.id; patient_id = $patient.id }
Write-Host "2. Nina booked the first doctor: appointment $($visit.id)"

$free = Invoke-RestMethod "$base/doctors/$($doctor2.id)/available-slots" -TimeoutSec 5
if ($free.id -notcontains $slot2.id) { throw 'Expected the second doctor to be available' }
Write-Host "3. The second doctor's slot is free: $($slot2.id)"

try {
    $null = Send-ClinicPost '/appointments' @{ slot_id = $slot2.id; patient_id = $patient.id }
    throw 'Expected HTTP 409, but the second appointment was created'
} catch {
    if (-not $_.Exception.Response -or [int]$_.Exception.Response.StatusCode -ne 409) { throw }
    Write-Host '4. HTTP 409: Nina already has an appointment at this time'
}
