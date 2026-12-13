import contextlib
from http.client import HTTPConnection
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time


@contextlib.contextmanager
def server(exe, storage):
    with socket.socket() as test:
        test.bind(("127.0.0.1", 0))
        port = test.getsockname()[1]
    with subprocess.Popen([exe, str(port), str(storage)], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as process:
        try:
            for attempt in range(50):
                if process.poll() is not None:
                    raise RuntimeError(process.communicate())
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=.1):
                        break
                except OSError:
                    time.sleep(.1)
            else:
                raise RuntimeError("Server did not start")

            def call(method, route, expected, data=None, raw=None):
                con = HTTPConnection("127.0.0.1", port, timeout=3)
                try:
                    body = raw if raw is not None else (json.dumps(data) if data is not None else None)
                    con.request(method, route, body=body, headers={"Content-Type": "application/json"})
                    response = con.getresponse()
                    result = response.read()
                    assert response.status == expected, (method, route, expected, response.status, result)
                    if response.status == 405:
                        assert response.headers["Allow"]
                    return json.loads(result) if result else None
                finally:
                    con.close()

            yield call
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)


stage1 = Path(__file__).resolve().with_name("stage1") / "clinic.exe"
stage2 = Path(__file__).resolve().parent / "bin/x64/Debug/clinic.exe"
with tempfile.TemporaryDirectory() as sample:
    storage = Path(sample).resolve() / "data.json"
    with server(stage1, storage) as q:
        assert q("GET", "/", 200)["iteration"] == 1
        doctor = q("POST", "/doctors", 201, {"name": "Demo doctor"})["id"]
        anna = q("POST", "/patients", 201, {"name": "Anna"})["id"]
        max_id = q("POST", "/patients", 201, {"name": "Max"})["id"]
        start = {"doctor_id": doctor, "start": "2030-01-15T10:30"}
        slot = q("POST", "/slots", 201, start)["id"]
        free = f"/doctors/{doctor}/available-slots"
        assert q("GET", free, 200)[0]["id"] == slot
        queue = f"/slots/{slot}/waitlist"
        q("GET", queue, 404)
        first = q("POST", "/appointments", 201, {"slot_id": slot, "patient_id": anna})
        assert q("GET", free, 200) == []

    with server(stage2, storage) as q:
        assert q("GET", "/", 200)["iteration"] == 2
        assert q("GET", f"/appointments/{first['id']}", 200) == first
        q("POST", "/slots", 409, start)
        q("POST", "/slots", 400, {**start, "start": "2030-02-29T10:30"})
        q("POST", "/patients", 400, raw="{bad")
        temp = q("POST", "/patients", 201, {"name": "Temporary"})["id"]
        assert q("PUT", f"/patients/{temp}", 200, {"name": "Renamed"})["name"] == "Renamed"
        q("DELETE", f"/patients/{temp}", 204)
        q("GET", f"/patients/{temp}", 404)
        q("DELETE", f"/doctors/{doctor}", 409)
        q("DELETE", f"/slots/{slot}", 409)
        q("PATCH", "/appointments", 405)
        request = {"slot_id": slot, "patient_id": max_id}
        q("POST", "/appointments", 409, request)
        assert q("POST", queue, 201, {"patient_id": max_id})["waiting"] == [max_id]
        q("POST", queue, 409, {"patient_id": max_id})
        third = q("POST", "/patients", 201, {"name": "Nina"})["id"]
        q("POST", queue, 201, {"patient_id": third})
        q("DELETE", f"/patients/{third}", 409)
        cancelled = q("POST", f"/appointments/{first['id']}/cancel", 200, {})
        assert cancelled["status"] == "cancelled"
        assert q("GET", free, 200) == []
        assert q("GET", queue, 200)["offered_to"] == max_id
        q("POST", f"/appointments/{first['id']}/cancel", 409, {})

    with server(stage2, storage) as q:
        assert q("GET", queue, 200)["offered_to"] == max_id
        assert q("GET", f"/appointments/{first['id']}", 200) == cancelled
        q("POST", "/appointments", 409, {"slot_id": slot, "patient_id": third})
        q("DELETE", f"{queue}/{max_id}", 204)
        assert q("GET", queue, 200)["offered_to"] == third
        booked = q("POST", "/appointments", 201, {"slot_id": slot, "patient_id": third})
        assert booked["status"] == "booked"
        assert q("GET", queue, 200)["offered_to"] is None

    with server(stage2, storage) as q:
        assert q("GET", "/appointments", 200) == [cancelled, booked]
        q("POST", f"/appointments/{booked['id']}/cancel", 200, {})
        assert q("GET", free, 200)[0]["id"] == slot

print("HTTP clinic: validation, booking, cancellation, FIFO, decline, restart and iteration migration passed")
