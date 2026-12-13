from pathlib import Path
import re
import subprocess
import sys
import tempfile


project = Path(__file__).resolve().parent
cpu = project / "bin/compositor/x64/Debug/compositor.exe"
io = project / "bin/dispatcher/x64/Debug/dispatcher.exe"


def execute(args, expected=0, cwd=None):
    p = subprocess.run([str(x) for x in args], cwd=cwd, capture_output=True, timeout=30)
    if p.returncode != expected:
        raise AssertionError((p.returncode, expected, p.stdout, p.stderr))
    return p.stdout


with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    sample = project / "rectangles.txt"
    expected = bytes((
        255, 0, 0, 255, 0, 0, 1, 2, 3,
        255, 0, 0, 0, 0, 255, 0, 255, 0,
        1, 2, 3, 0, 255, 0, 0, 255, 0,
    ))
    for mode in ("single", "mutex"):
        image = tmp / f"{mode}.ppm"
        result = execute([cpu, 3, 3, 1, 2, 3, sample, image, mode, 4, 1, 1])
        assert b"Pixel (1,1): 0 0 255 priority=2 owner=2" in result
        assert image.read_bytes() == b"P6\n3 3\n255\n" + expected
    execute([cpu, 3, 3, 1, 2, 3, sample, tmp / "unused.ppm", "single", 1, 3, 0], 1)
    broken = tmp / "broken.txt"
    broken.write_text("0 0 -1 1 0 0 0 1\n")
    execute([cpu, 3, 3, 1, 2, 3, broken, tmp / "unused.ppm", "single", 1], 1)

    custom = tmp / "large streams.py"
    custom.write_text('import sys\nsys.stdout.write("A" * 250000)\nsys.stderr.write("B" * 260000)\n')
    tasks = tmp / "tasks.txt"
    tasks.write_text((project / "tasks.txt").read_text(encoding="utf-8") +
                     f'\n"{sys.executable}" "{custom}"\n', encoding="utf-8")
    for mode in ("sync", "async"):
        report = tmp / f"{mode}.txt"
        execute([io, tasks, 2, report, mode], cwd=tmp)
        # Child output and Windows system error messages may use local encodings.
        content = report.read_text(encoding="utf-8", errors="replace")
        blocks = re.split(r"(?m)^Задача #\d+\n", content)
        assert "Код завершения: 7" in blocks[2]
        assert "--- stdout ---\nShort stdout\n--- stderr ---\nShort stderr" in blocks[2]
        assert "Ошибка запуска:" in blocks[3]
        assert blocks[4].count("Repeated stdout") >= 12000
        assert "--- stdout ---\n--- stderr ---\n" in blocks[5]
        assert "A" * 250000 in blocks[6] and "B" * 260000 in blocks[6]
        journal = [int(item) for item in re.findall(r"(?m)^  задача #(\d+)$", content)]
        assert sorted(journal) == list(range(1, 7)), journal
        if mode == "sync":
            assert journal == list(range(1, 7)), journal
        else:
            assert journal.index(2) < journal.index(1), journal
    execute([io, tasks, "2abc", tmp / "unused.txt", "async"], 1)

print("Lab 2 checks passed: PPM, clipping, priority, pixel query, process outputs, errors, completion order.")
