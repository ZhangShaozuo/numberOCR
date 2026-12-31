"""Shared two-Enter control and reporting for the CLI and debug HAP."""
import json
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess as sp
import sys
import threading
import time

HERE = Path(__file__).resolve().parent
PROGRESS = re.compile(r'^\[(\d+)(?:/(\d+))?\]\s*(.*)')
WARN = re.compile(r'\b(error|failed|warning|cannot|unavailable|denied|not available)\b', re.I)


class Reporter:
    def __init__(self, output):
        self.directory = output.parent / output.stem
        self.directory.mkdir(parents=True, exist_ok=True)
        self.lock = threading.Lock()
        self.live = False

    def log(self, message, name='ocr.log'):
        with self.lock, (self.directory / name).open('a', encoding='utf-8') as out:
            print(time.strftime('%H:%M:%S'), message, file=out)

    def show(self, message, live=False):
        with self.lock:
            if self.live:
                print('\r' + ' '*72 + '\r', end='')
            self.live = live and sys.stdout.isatty()
            print(message, end='' if self.live else '\n', flush=True)

    def inference(self, number, line):
        self.log(f'[{number}] {line}')
        progress = PROGRESS.match(line)
        if progress:
            current, total, detail = progress.groups()
            avg = re.search(r'avg total=([0-9.]+)ms', detail)
            suffix = f" | {avg.group(1)} ms/img" if avg else ''
            counter = f"{current}/{total}" if total else current
            self.show(f'Round {number} | {counter}{suffix}', live=True)
        elif line.lower().startswith('inference'):
            self.show(line, live=True)
        elif not line.startswith('done:') and (WARN.search(line) or line.startswith('OCR_ERROR')):
            self.show(line)

    def summary(self, number, path, seconds):
        # Keep the original detailed timing table on disk; display one compact summary.
        with path.open(encoding='utf-8') as inp:
            rows = [json.loads(line) for line in inp if line.strip()]
        ok = [r for r in rows if 'error' not in r]
        times = sorted(float(r['total_ms']) for r in ok if 'total_ms' in r)
        hits = sum(bool(r.get('phones')) for r in ok)
        elapsed = f'{seconds:.2f}s | ' if seconds is not None else ''
        line = f'Round {number} done | {elapsed}{len(rows)} images'
        if ok:
            line += f' | hits {hits}/{len(ok)}'
        if times:
            line += f' | avg {sum(times)/len(times):.1f} ms | P90 {times[int(.9*len(times))]:.1f} ms'
        if len(ok) < len(rows):
            line += f' | failed {len(rows)-len(ok)}'
        self.show(line)
        self.log(line)
        analyzer = HERE / 'analyze_phone_out.py'
        if ok and analyzer.is_file():
            result = sp.run([sys.executable, str(analyzer), str(path)],
                            env=dict(os.environ, PYTHONIOENCODING='utf-8'),
                            stdin=sp.DEVNULL, stdout=sp.PIPE, stderr=sp.STDOUT, timeout=120)
            self.log(f'Round {number}\n' + result.stdout.decode('utf-8','replace').rstrip())
            result.check_returncode()


class Capture:
    """One persistent PowerShell instance. Only the Python host reads the keyboard."""
    def __init__(self, target, report):
        self.target, self.report = target, report
        self.proc = None
        self.events = queue.Queue()
        self.stopping = False
        self.started = False
        self.lock = threading.Lock()

    def _reader(self):
        try:
            for raw in self.proc.stdout:
                line = raw.decode('utf-8-sig','replace').strip()
                if line in ('XPOWER_READY','XPOWER_STARTED','XPOWER_EXPORTED'):
                    self.events.put(line)
                else:
                    self.report.log(line,'capture.log')
        finally:
            self.events.put('EOF')

    def _expect(self, event, timeout):
        try:
            actual = self.events.get(timeout=timeout)
        except queue.Empty:
            actual = 'timeout'
        if actual != event:
            raise RuntimeError(f'XPower {event}: {actual}. See {self.report.directory / "capture.log"}')

    def _send(self, token):
        self.proc.stdin.write((token+'\n').encode('ascii'))
        self.proc.stdin.flush()

    def _close(self):
        if self.proc is None:
            return
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            self.proc.wait(timeout=5)
        except sp.TimeoutExpired:
            self.proc.terminate()
            self.proc.wait(timeout=10)
        self.reader.join(timeout=3)
        self.proc.stdout.close()

    def __enter__(self):
        self.report.show('Results: ' + str(self.report.directory.resolve()))
        if os.environ.get('OCR_POWER') == '0':
            self.report.show('XPower disabled (OCR_POWER=0).')
            return self
        exe = shutil.which('powershell.exe') or shutil.which('pwsh')
        script = HERE / 'Capture-XPower.ps1'
        if not exe or not script.is_file():
            raise RuntimeError('PowerShell and workload/Capture-XPower.ps1 are required for XPower.')
        self.report.show('XPower: exporting baseline...')
        self.proc = sp.Popen([exe, '-NoLogo','-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass',
                              '-File',str(script),'-Controlled','-Target',self.target,
                              '-OutputRoot',str(self.report.directory.resolve())],
                             stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT,
                             creationflags=getattr(sp, 'CREATE_NO_WINDOW', 0))
        self.reader = threading.Thread(target=self._reader, daemon=True)
        self.reader.start()
        try:
            self._expect('XPOWER_READY', 600)
        except BaseException:
            self._close()
            raise
        return self

    def start(self):
        input('READY | ENTER to start\n')
        if self.proc:
            self._send('START')
            self._expect('XPOWER_STARTED', 30)
        self.started = True
        self.report.show('Running | ENTER to stop')

    def stop(self):
        # Do not wait on USB or database I/O before requesting OCR cancellation.
        with self.lock:
            if self.stopping or not self.started:
                return
            self.stopping = True
            if self.proc:
                try:
                    self._send('STOP')
                except OSError as exc:
                    self.report.show(f'XPower stop signal failed: {exc}')

    def __exit__(self, kind, error, traceback):
        if self.proc is None:
            return
        try:
            if self.started:
                self.stop()
                self.report.show('XPower: exporting final snapshot and logs...')
                self._send('EXPORT')
                self._expect('XPOWER_EXPORTED', 900)
                if self.proc.wait(timeout=15):
                    raise RuntimeError('PowerShell returned an error')
                self.report.show('XPower export complete.')
        except Exception as exc:
            msg = f'XPower export incomplete: {exc}. Check {self.report.directory}'
            if kind is None:
                raise RuntimeError(msg) from exc
            self.report.show(msg)
        finally:
            self._close()
