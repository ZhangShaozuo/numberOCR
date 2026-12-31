"""Drive the signed debug HAP through HDC. No executable is pushed or run by shell."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tarfile
import tempfile
import threading
import time
import uuid

PROJECT = Path(__file__).resolve().parents[1]
WORK = PROJECT.parent / 'workload'
sys.path.insert(0, str(WORK))
from xpower import Capture, Reporter
MODELS = ('det.ms', 'rec.ms', 'keys.txt', 'line_cls.ms')
SERVICE = 'OcrServiceExtensionAbility'
UI = 'EntryAbility'
BASE = './data/storage/el2/base/files'


def prepare(source, stage):
    """Copy only allowlisted regular images, rejecting traversal, links and case collisions."""
    images = stage / 'imgs'
    images.mkdir()
    with tarfile.open(source, 'r:*') as tar:
        index = {}
        for member in tar:
            name = member.name
            while name.startswith('./'):
                name = name[2:]
            if name in index:
                raise ValueError('Duplicate tar entry')
            index[name] = member
        listing = index.get('phone_test/list.txt')
        if not listing or not listing.isfile() or listing.size > 4*1024*1024:
            raise ValueError('Need phone_test/list.txt')
        names = []
        unique = {}
        for line in tar.extractfile(listing).read().decode('utf-8-sig').splitlines():
            line = line.rstrip()
            if not line:
                continue
            if line.startswith('./'):
                line = line[2:]
            if not re.fullmatch(r'imgs/[^/\\:*?"<>|\x00-\x1f]+\.(jpg|jpeg|png|bmp)', line, re.I):
                raise ValueError('Expect imgs/<filename>.jpg, .jpeg, .png or .bmp')
            entry = index.get('phone_test/' + line)
            if not entry or not entry.isfile() or not 0 < entry.size <= 256*1024*1024:
                raise ValueError('Missing, empty, linked or oversized test image')
            if unique.setdefault(line.casefold(), line) != line:
                raise ValueError('Image names differ only by case')
            dest = stage / line
            if not dest.exists():
                if dest.is_reserved():
                    raise ValueError('Reserved Windows filename')
                with tar.extractfile(entry) as inp, dest.open('xb') as out:
                    shutil.copyfileobj(inp, out)
            names.append(line)
    if not names:
        raise ValueError('Empty image list')
    (stage / 'list.txt').write_bytes(('\n'.join(names)+'\n').encode('utf-8'))
    return len(names)


def execute(*cmd, timeout=90):
    result = sp.run(list(map(str, cmd)), stdin=sp.DEVNULL, stdout=sp.PIPE,
                    stderr=sp.STDOUT, timeout=timeout)
    msg = result.stdout.decode('utf-8', 'replace').strip()
    if result.returncode or re.search(r'(?i)\[(fail|error)\]|^error:|permission denied|not support|failed to start', msg):
        raise RuntimeError(msg or 'HDC command failed')
    return msg


class Device:
    def __init__(self, bundle, session):
        targets = [t.strip() for t in execute('hdc','list','targets').splitlines() if t.strip()]
        if len(targets) != 1 or 'empty' in targets[0].lower() or len(targets[0].split()) != 1:
            raise RuntimeError('Connect exactly one authorized HDC target.')
        self.target = targets[0]
        self.bundle = bundle
        self.session = session
        self.root = BASE + '/ocr_' + session

    def call(self, *args, **kwargs):
        return execute('hdc', '-t', self.target, *args, **kwargs)

    def sandbox(self, *args):
        return self.call('shell', '-b', self.bundle, *args)

    def send(self, src, folder=''):
        self.call('file','send','-b',self.bundle,src,self.root+folder+'/')

    def receive(self, name, dest):
        dest.unlink(missing_ok=True)
        self.call('file','recv','-b',self.bundle,self.root+'/'+name,dest,timeout=60)
        if not dest.is_file():
            raise RuntimeError('HDC could not retrieve '+name)

    def launch(self, ability, run=False, mode=None):
        params = ['--ps','session',self.session] if run else []
        if run and ability == UI:
            params += ['--ps','mode','ui']
        if mode:
            params += ['--ps','mode',mode]
        reply = self.call('shell','aa','start','-b',self.bundle,'-a',ability,*params)
        if reply and 'success' not in reply.lower():
            print(reply)

    def deploy(self, stage):
        for attempt in range(10):
            try:
                self.sandbox('mkdir','-p',self.root+'/phone_test/imgs')
                break
            except RuntimeError:
                if attempt == 9:
                    raise
                time.sleep(0.5)
        for name in MODELS:
            self.send(WORK/'models'/name)
        self.send(stage/'list.txt','/phone_test')
        files = sorted((stage/'imgs').iterdir())
        for i, path in enumerate(files, 1):
            self.send(path, '/phone_test/imgs')
            if i == len(files):
                print(f'Prepared {i}/{len(files)} images')
        (stage/'armed').write_text('1')
        self.send(stage/'armed')

    def stop(self, stage):
        (stage/'STOP').write_text('1')
        self.send(stage/'STOP')


def collect(dev, number, expected, output, log, seconds):
    name = f'round_{number}.jsonl'
    part = output.with_suffix('.part')
    dev.receive(name, part)
    with part.open(encoding='utf-8') as fp:
        rows = sum(1 for line in fp if 'image' in json.loads(line))
    if rows != expected:
        raise RuntimeError(f'Round {number}: got {rows} of {expected} records')
    part.replace(output)
    dev.sandbox('rm',dev.root+'/'+name)
    log.summary(number, output, seconds)


def monitor(dev, stage, output, count, enter, poll, log=None, stop_request=None):
    log = log or Reporter(output)
    offset = completed = 0
    last = time.monotonic()
    stopping = None
    started = False
    while True:
        now = time.monotonic()
        if enter.is_set() and stopping is None:
            if stop_request is None:
                dev.stop(stage)
            else:
                stop_request()
            stopping = now
        if stopping is not None and now-stopping > 90:
            raise TimeoutError('No stop confirmation from HAP')
        if now-last > (180 if started else 40):
            raise TimeoutError('No progress. Check system signing, debug sandbox, HAP and HiLog.')
        events_path = stage / 'events.log'
        try:
            dev.receive('events.log',events_path)
        except RuntimeError:
            if started:
                raise
            time.sleep(0.5)
            continue
        with events_path.open('rb') as f:
            f.seek(offset)
            for raw in f:
                if not raw.endswith(b'\n'):
                    break
                offset += len(raw)
                last = time.monotonic()
                line = raw.decode('utf-8','replace').strip()
                log.inference(completed+1, line)
                fields = line.split()
                if line.startswith('ERROR '):
                    raise RuntimeError(line)
                if line.startswith('START '):
                    started = True
                    if int(fields[1]) != count:
                        raise RuntimeError('Device list length mismatch')
                if line.startswith('ROUND '):
                    n = int(fields[1])
                    if n != completed+1 or int(fields[2]) != count:
                        raise RuntimeError('Unexpected round or image count')
                    collect(dev,n,count,output,log,float(fields[3]))
                    completed = n
                if line.startswith('STOPPED '):
                    if int(fields[1]) != completed:
                        raise RuntimeError('Missing final result')
                    return completed
        if stopping is None:
            enter.wait(poll)
        else:
            time.sleep(0.4)


def wait_enter(event, stop_request):
    try:
        if os.name == 'nt':
            import msvcrt
            while msvcrt.getwch() not in ('\r','\n'):
                pass
        else:
            sys.stdin.buffer.raw.readline()
    except (EOFError, OSError):
        pass
    try:
        stop_request()
    except Exception as exc:
        print('Stop request failed, retrying:', exc)
    finally:
        event.set()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('combination', nargs='*')
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--headless',action='store_true',help='start only ServiceExtensionAbility')
    modes.add_argument('--ui',action='store_true',help='foreground UIAbility, no service')
    parser.add_argument('--install', type=Path,help='install a signed debug HAP before testing')
    parser.add_argument('--poll', type=float, default=2.0, help='event retrieval interval in seconds, 0.5–15')
    args = parser.parse_args()
    if args.combination not in ([],['phone_test','1','1']) or not 0.5 <= args.poll <= 15:
        parser.error('Use phone_test 1 1 and a polling interval between 0.5 and 15 s')
    bundle = json.loads((PROJECT/'AppScope/app.json5').read_text(encoding='utf-8'))['app']['bundleName']
    if not re.fullmatch(r'[A-Za-z][A-Za-z0-9_.]+', bundle):
        raise ValueError('Invalid bundle name')
    source = WORK/'data/phone_test.tar'
    missing = [str(p) for p in [source, WORK/'analyze_phone_out.py']+[WORK/'models'/n for n in MODELS]
               if not p.is_file() or not p.stat().st_size]
    if missing:
        raise FileNotFoundError('Missing inputs:\n'+'\n'.join(missing))
    if not shutil.which('hdc'):
        raise RuntimeError('Add HarmonyOS SDK toolchains to PATH')
    dev = Device(bundle, uuid.uuid4().hex)
    if args.install:
        if not args.install.is_file() or args.install.suffix != '.hap':
            raise ValueError('Supply a signed .hap file')
        print(dev.call('install','-r',args.install.resolve(),timeout=240))
    output = PROJECT/'results'/('phone_test_id1_bank1_'+time.strftime('%Y%m%d_%H%M%S')+'_'+dev.session[:8]+'.jsonl')
    output.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp)
        count = prepare(source, stage)
        print('Device:', dev.target)
        log = Reporter(output)
        log.log('Device directory: '+dev.root)
        running = False
        if args.headless:
            dev.launch(SERVICE, run=True, mode='prepare')
        else:
            dev.launch(UI)
        try:
            dev.deploy(stage)
            print('Mode:', UI if args.ui else SERVICE)
            with Capture(dev.target,log) as power:
                power.start()
                running = True
                dev.launch(UI if args.ui else SERVICE, run=True)
                enter = threading.Event()
                stop_lock = threading.Lock()
                sent = False

                def request_stop():
                    nonlocal sent
                    with stop_lock:
                        if not sent:
                            power.stop()
                            dev.stop(stage)
                            sent = True

                threading.Thread(target=wait_enter, args=(enter,request_stop), daemon=True).start()
                try:
                    rounds = monitor(dev,stage,output,count,enter,args.poll,log,request_stop)
                    running = False
                finally:
                    # A failed monitor must still request shutdown before the final snapshot.
                    if running:
                        request_stop()
                log.show(f'Stopped | {rounds} full rounds')
            if rounds:
                print('Last complete result:',output)
        finally:
            if running:
                try:
                    dev.stop(stage)
                except Exception as exc:
                    print('Could not confirm stop:',exc)
                print('After confirming the worker stopped, remove this session only:')
                print('hdc -t',dev.target,'shell -b',bundle,'rm -r',dev.root)
            else:
                try:
                    dev.sandbox('rm','-r',dev.root)
                finally:
                    if args.headless:
                        dev.launch(SERVICE, run=True, mode='finish')


if __name__ == '__main__':
    try:
        main()
    except (Exception, KeyboardInterrupt) as error:
        print('ERROR:',error or 'Interrupted',file=sys.stderr)
        sys.exit(1)
