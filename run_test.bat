@echo off & goto :windows
r"""
:windows
setlocal EnableExtensions DisableDelayedExpansion
cd /d "%~dp0" || exit /b 1
where hdc.exe >nul 2>nul || (echo ERROR: Add HarmonyOS SDK toolchains to PATH. & exit /b 1)
where python.exe >nul 2>nul || (echo ERROR: Install Python 3.8+ and add python.exe to PATH. & exit /b 1)
python -u -x "%~f0" %*
exit /b %errorlevel%
"""
# Single-file Windows batch + Python 3.8+. The -x switch skips the first line.
# Usage: .\run_test.bat phone_test 1 1   (or double-click)
import io
import os
import queue
import subprocess as sp
import sys
import tempfile
import threading
import time
import uuid
from pathlib import Path

FILES = ["bin/ppocr_phone", "models/det.ms", "models/rec.ms",
         "models/line_cls.ms", "models/keys.txt", "data/phone_test.tar"]
TAG = time.strftime("%Y%m%d_%H%M%S") + "_" + uuid.uuid4().hex[:8]
REMOTE = "/data/local/tmp/ppocr/power_" + TAG
HDC = ["hdc"]
OUT = Path("results") / ("phone_test_id1_bank1_" + TAG + ".jsonl")

ANALYZER = Path("analyze_phone_out.py")
ANALYZE = ANALYZER.is_file()

# Run continuously on the phone, streaming both inference output channels.
# The stop command targets this run's own executable, never a process name.
RUNNER = r"""#!/system/bin/sh
if [ "$1" = stop ]; then
    : > STOP || exit 1
    if [ -s child.pid ]; then
        read -r pid < child.pid
        case "$pid" in
            ''|*[!0-9]*) ;;
            *)
                if [ "$(readlink /proc/$pid/exe 2>/dev/null)" = "$(pwd -P)/ppocr_phone" ]; then
                    kill -TERM "$pid" 2>/dev/null || :
                fi ;;
        esac
    fi
    exit 0
fi

ANALYZE=0
n=0
while [ ! -f STOP ]; do
    rm -f phone_test/out.jsonl || { echo OCR_FAILED; exit 1; }
    echo "OCR_BEGIN $((n+1))" || exit 1
    ./ppocr_phone det.ms rec.ms keys.txt phone_test/list.txt phone_test/out.jsonl 4 first splitmid line_cls.ms 0.05 - 0.3 10 1 1 </dev/null 2>&1 &
    pid=$!
    echo "$pid" > child.pid
    if [ -f STOP ]; then kill -TERM "$pid" 2>/dev/null || :; fi
    wait "$pid" 2>/dev/null
    rc=$?
    rm -f child.pid
    printf '\n'
    if [ "$rc" -ne 0 ] || [ ! -s phone_test/out.jsonl ]; then
        [ -f STOP ] && break
        echo "OCR_ERROR exit=$rc or missing output"
        echo OCR_FAILED
        exit 1
    fi
    mv -f phone_test/out.jsonl last.jsonl || { echo OCR_FAILED; exit 1; }
    n=$((n+1))
    # Protect the completed output while the PC reads it and the next round runs.
    snapshot=0
    if [ "$ANALYZE" = 1 ]; then
        if ln last.jsonl "stats_$n.jsonl" 2>/dev/null || cp last.jsonl "stats_$n.jsonl"; then
            snapshot=1
        fi
    fi
    lines=$(wc -l < last.jsonl)
    bytes=$(wc -c < last.jsonl)
    echo "OCR_ROUND $n $lines $bytes $snapshot" || exit 1
done
echo "OCR_DONE $n"
"""

def hdc(*args, timeout=60):
    result = sp.run(HDC + list(args), stdin=sp.DEVNULL, stdout=sp.PIPE,
                    stderr=sp.STDOUT, timeout=timeout)
    msg = result.stdout.decode("utf-8", "replace").strip()
    if result.returncode:
        raise RuntimeError(msg or "hdc failed: " + " ".join(args))
    return msg

def shell(command):
    reply = hdc("shell", command + " && echo OCR_CMD_OK", timeout=120)
    if "OCR_CMD_OK" not in reply.splitlines():
        raise RuntimeError("Phone command failed: " + command + "\n" + reply)

def prepare():
    for item in FILES:
        if not Path(item).is_file() or not Path(item).stat().st_size:
            raise RuntimeError("Missing or empty file: " + item)
    OUT.parent.mkdir(exist_ok=True)
    targets = [s.strip() for s in hdc("list", "targets").splitlines() if s.strip()]
    if len(targets) != 1 or "empty" in targets[0].lower() or any(c.isspace() for c in targets[0]):
        raise RuntimeError("Connect exactly one authorized HDC target. Found: " + str(targets))
    HDC.extend(["-t", targets[0]])
    print("Target:", targets[0], "  Phone directory:", REMOTE)
    shell("mkdir -p /data/local/tmp/ppocr && mkdir " + REMOTE)

def deploy():
    print("[1/3] Sending program, models and phone_test once...")
    with tempfile.TemporaryDirectory() as tmp:
        runner = Path(tmp) / "runner.sh"
        code = RUNNER.replace("ANALYZE=0", "ANALYZE=" + str(int(ANALYZE)))
        runner.write_bytes(code.replace("\r\n", "\n").encode("ascii"))
        for path in [Path(f) for f in FILES] + [runner]:
            hdc("file", "send", str(path), REMOTE + "/" + path.name, timeout=900)
    checks = " && ".join("[ -s " + Path(f).name + " ]" for f in FILES + ["runner.sh"])
    shell("cd " + REMOTE + " && " + checks + " && chmod +x ppocr_phone"
          " && tar xf phone_test.tar && [ -s phone_test/list.txt ]"
          " && [ -d phone_test/imgs ] && rm -f phone_test.tar")
    if not ANALYZE:
        print("analyze_phone_out.py missing. Showing inference logs, elapsed time and JSONL line counts.")
    print("[2/3] READY. No inference yet. Start idle power measurement now.")
    input("Press ENTER to START continuous inference...")

def stop():
    print("Sending stop request to the phone...")
    shell("cd " + REMOTE + " && sh runner.sh stop")

def enter_pressed():
    if os.name == "nt":
        import msvcrt
        return msvcrt.kbhit() and msvcrt.getwch() in ("\r", "\n")
    import select
    if select.select([sys.stdin], [], [], 0)[0]:
        sys.stdin.readline()
        return True
    return False

def analyze(number, path):
    # Run on the PC and print the full report together, labeled by round.
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    result = sp.run([sys.executable, str(ANALYZER), str(path)], env=env,
                    stdin=sp.DEVNULL, stdout=sp.PIPE, stderr=sp.STDOUT, timeout=120)
    report = result.stdout.decode("utf-8", "replace").rstrip()
    print(f"\n=== Round {number} | analyze_phone_out.py ===\n{report}\n=== End of round {number} report ===", flush=True)
    result.check_returncode()

def measure():
    print("RUNNING phone_test 1 1. Press ENTER again to STOP.")
    start = time.monotonic()
    state = {"done": None, "round": 0, "began": start, "last": start, "saved": 0, "analyzed": 0}
    jobs = queue.Queue()
    proc = sp.Popen(HDC + ["shell", "cd " + REMOTE + " && sh runner.sh run"],
                    stdin=sp.DEVNULL, stdout=sp.PIPE, stderr=sp.STDOUT)

    def summaries():
        while True:
            job = jobs.get()
            if job is None:
                return
            number, size = job
            remote = REMOTE + f"/stats_{number}.jsonl"
            part = OUT.with_suffix(".part")
            try:
                hdc("file", "recv", remote, str(part), timeout=300)
                if size <= 0 or part.stat().st_size != size:
                    raise RuntimeError("Incomplete JSONL transfer")
                part.replace(OUT)
                state["saved"] = number
                analyze(number, OUT)
                state["analyzed"] = number
            except Exception as exc:
                print(f"[Round {number}] Report failed: {exc}", flush=True)
            finally:
                try:
                    shell("rm -f " + remote)
                except Exception as exc:
                    print("Snapshot cleanup warning:", exc)

    def report():
        # Universal newlines handles both normal lines and terminal progress using CR.
        with io.TextIOWrapper(proc.stdout, encoding="utf-8", errors="replace", newline=None) as stream:
            for raw in stream:
                now = time.monotonic()
                state["last"] = now
                line = raw.rstrip("\r\n")
                fields = line.split()
                if len(fields) == 2 and fields[0] == "OCR_BEGIN" and fields[1].isdigit():
                    state["began"] = now
                    state["round"] = int(fields[1])
                    print(f"\n=== Round {fields[1]} START | {time.strftime('%H:%M:%S')} | ENTER to stop ===", flush=True)
                elif len(fields) == 5 and fields[0] == "OCR_ROUND" and all(x.isdigit() for x in fields[1:]):
                    number, count, size, ready = map(int, fields[1:])
                    elapsed = now - state["began"]
                    print(f"=== Round {number} DONE | {elapsed:.2f} s | JSONL lines: {count} | Total: {now-start:.2f} s ===", flush=True)
                    state["round"] = 0
                    if ready:
                        jobs.put((number, size))
                    elif ANALYZE:
                        print(f"[Round {number}] Could not create the analysis snapshot.")
                elif line.startswith("OCR_DONE ") and line[9:].isdigit():
                    state["done"] = int(line[9:])
                elif line == "OCR_FAILED":
                    state["done"] = -1
                elif line:
                    print(line, flush=True)

    worker = threading.Thread(target=summaries, daemon=True)
    worker.start()
    reader = threading.Thread(target=report, daemon=True)
    reader.start()
    try:
        while proc.poll() is None:
            if enter_pressed():
                break
            now = time.monotonic()
            if now - state["last"] >= 5:
                state["last"] = now
                number = state["round"]
                if number:
                    print(f"[Round {number}] Running for {now-state['began']:.0f} s | ENTER to stop", flush=True)
                else:
                    print(f"Waiting for phone output | {now-start:.0f} s | ENTER to stop", flush=True)
            time.sleep(0.1)
    except KeyboardInterrupt:
        print("Interrupted.")
    finally:
        if proc.poll() is None:
            try:
                stop()
                if proc.poll() is None:
                    print("Waiting for device confirmation. If TERM is unavailable, the batch will finish.")
                proc.wait()
            finally:
                if proc.poll() is None:
                    proc.terminate()
        stopped = time.monotonic()
        reader.join()
        jobs.put(None)
        if state["done"] is not None:
            print("Inference ended. Finishing reports...", flush=True)
        worker.join()
    if state["done"] is None:
        raise RuntimeError("No normal completion marker. Check the HDC connection and the OCR log above.")
    if state["done"] < 0:
        return -1, False, False
    print("STOPPED. Full rounds:", state["done"], " Elapsed: %.2f s" % (stopped-start))
    n = state["done"]
    return n, n > 0 and state["saved"] == n, n > 0 and state["analyzed"] == n

def main():
    if sys.argv[1:] not in ([], ["phone_test", "1", "1"]):
        raise RuntimeError("Only supported command: .\\run_test.bat phone_test 1 1")
    prepare()
    running = False
    saved = False
    fetching = False
    try:
        deploy()
        running = True
        rounds, saved, analyzed = measure()
        running = False
        if rounds < 0:
            raise RuntimeError("OCR failed. See the device log above.")
        print("[3/3] Finalizing results and cleaning up...")
        if rounds and not saved:
            fetching = True
            part = OUT.with_suffix(".part")
            expected = int(hdc("shell", "wc -c < " + REMOTE + "/last.jsonl").strip())
            hdc("file", "recv", REMOTE + "/last.jsonl", str(part), timeout=300)
            if not part.exists() or not expected or part.stat().st_size != expected:
                raise RuntimeError("Could not retrieve last.jsonl")
            part.replace(OUT)
            fetching = False
            saved = True
        if saved:
            print("Result:", OUT.resolve())
        else:
            print("Stopped before the first completed round. No result saved.")
    finally:
        if running:
            try:
                stop()
            except Exception as err:
                print("WARNING: stop not confirmed:", err)
            print("Check the phone for remaining files/processes:", REMOTE)
            print("After reconnecting, stop with: hdc -t", HDC[-1], 'shell "cd ' + REMOTE + ' && sh runner.sh stop"')
            print("After stopping, clean up: hdc -t", HDC[-1], 'shell "rm -rf ' + REMOTE + '"')
        elif fetching:
            print("Transfer failed. Retry with: hdc -t", HDC[-1], "file recv", REMOTE + "/last.jsonl", OUT)
            print("After recovery, clean up: hdc -t", HDC[-1], 'shell "rm -rf ' + REMOTE + '"')
            shell("cd " + REMOTE + " && rm -rf phone_test stats_*.jsonl")
        else:
            shell("rm -rf " + REMOTE)
    if saved and ANALYZE and not analyzed:
        analyze(rounds, OUT)

if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(errors="replace")
        main()
    except (Exception, KeyboardInterrupt) as exc:
        print("ERROR:", exc or "Interrupted")
        sys.exit(1)
