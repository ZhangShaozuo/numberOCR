"""Run on Linux with python3 -m unittest discover -s test_hap/tests -v."""
import contextlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import unittest
import shutil

HAP = Path(__file__).resolve().parents[1]
WORK = HAP.parent / 'workload'
sys.path.insert(0, str(HAP/'tools'))
import run_hap as controller
from ui_project import generate


class Fixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name)/'session'
        cpp = HAP/'entry/src/main/cpp'
        subprocess.run(['g++','-std=c++17','-pthread','-I'+str(cpp),'-I'+str(WORK/'src'),
                        cpp/'session.cpp',HAP/'tests/session_test.cpp','-o',cls.binary],check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.stage = self.dir/'staging'
        self.stage.mkdir()
        self.device = self.dir/'device'
        self.device.mkdir()

    def package(self, names):
        source = self.dir/'phone_test.tar'
        with tarfile.open(source, 'w') as tar:
            for name, data in [('list.txt',('\n'.join(names)+'\n').encode()),('imgs/mock.jpg',b'x')]:
                info = tarfile.TarInfo('phone_test/'+name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        return source

    def test_reject_escape(self):
        with self.assertRaises(ValueError):
            controller.prepare(self.package(['imgs/../../secret.jpg']),self.stage)

    def test_profiles(self):
        for p in HAP.rglob('*.json*'):
            if p.suffix in ('.json','.json5') and 'build' not in p.parts and 'oh_modules' not in p.parts:
                json.loads(p.read_text(encoding='utf-8'))
        ui = self.dir/'ui'
        generate(HAP,ui)
        for project in (HAP,ui):
            main = project/'entry/src/main'
            cfg = json.loads((main/'module.json5').read_text())['module']
            self.assertEqual('extensionAbilities' in cfg, project == HAP)
            for item in cfg['abilities'] + cfg.get('extensionAbilities',[]):
                self.assertTrue((main/item['srcEntry']).is_file())
        self.assertFalse(any('ServiceExtensionAbility' in f.read_text() for f in ui.rglob('*.ets')))

    def test_commands(self):
        device = object.__new__(controller.Device)
        device.bundle = 'com.example.numberocr'
        device.session = 'a'*32
        calls = []
        device.call = lambda *args: calls.append(args)
        device.launch(controller.UI)
        device.launch(controller.SERVICE,True)
        self.assertNotIn('--ps',calls[0])
        self.assertEqual(calls[1], ('shell','aa','start','-b',device.bundle,'-a',
            'OcrServiceExtensionAbility','--ps','session',device.session))

    def test_control_loop(self):
        count = controller.prepare(self.package(['imgs/mock.jpg']*20),self.stage)
        root = self.device
        shutil.copytree(self.stage,root/'phone_test')
        for name in controller.MODELS + ('armed',):
            (root/name).write_bytes(b'x')
        class Fake:
            def receive(self, name, target):
                if not (root/name).exists():
                    raise RuntimeError('not ready')
                shutil.copyfile(root/name,target)

            def sandbox(self, action, name):
                assert action == 'rm'
                Path(name).unlink()

            def stop(self, stage):
                (root/'STOP').touch()

        fake = Fake()
        fake.root = str(root)
        enter = threading.Event()
        def stop_in_third():
            until = time.monotonic()+8
            while time.monotonic() < until:
                if (root/'events.log').exists() and 'BEGIN 3' in (root/'events.log').read_text():
                    break
                time.sleep(.02)
            enter.set()
        worker = subprocess.Popen([self.binary,root])
        try:
            threading.Thread(target=stop_in_third,daemon=True).start()
            output = self.dir/'result.jsonl'
            with contextlib.redirect_stdout(io.StringIO()) as log:
                n = controller.monitor(fake,self.stage,output,count,enter,.05)
            self.assertEqual(n,2)
            self.assertEqual(worker.wait(timeout=3),0)
            self.assertEqual(len(output.read_text().splitlines()),20)
            self.assertIn('Round 2 done',log.getvalue())
            self.assertIn('[20] test progress',(self.dir/'result/ocr.log').read_text())
            self.assertNotIn('ENTER stops',log.getvalue())
            self.assertFalse(list(root.glob('*.jsonl')))
            self.assertNotEqual(subprocess.run([self.binary,root]).returncode,0)
        finally:
            if worker.poll() is None:
                worker.kill()
                worker.wait()

    def test_not_armed_and_missing_inputs(self):
        self.assertNotEqual(subprocess.run([self.binary,self.device]).returncode,0)
        (self.device/'armed').touch()
        self.assertNotEqual(subprocess.run([self.binary,self.device]).returncode,0)
        self.assertTrue((self.device/'events.log').read_text().startswith('ERROR '))

if __name__ == '__main__':
    unittest.main()
