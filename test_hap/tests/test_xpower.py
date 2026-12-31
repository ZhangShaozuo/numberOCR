"""Exercise the two-Enter host protocol without an attached phone or PowerShell."""
import contextlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'workload'))
import xpower

# Use a real subprocess and pipes, substituting only the PowerShell child.
CHILD = """
import sys
mode = sys.argv[1]
if mode == 'clock':
    print('phone clock unavailable')
    sys.exit(1)
print('XPOWER_READY')
assert input() == 'START'
print('XPOWER_STARTED')
assert input() == 'STOP'
assert input() == 'EXPORT'
if mode == 'partial':
    print('missing dubai.db')
    sys.exit(1)
print('XPOWER_EXPORTED')
"""


class PowerTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.report = xpower.Reporter(Path(tmp.name)/'sample.jsonl')
        self.mode = 'success'
        self.console = io.StringIO()
        real_popen = subprocess.Popen

        def launch(args, **kwargs):
            self.assertIn('-Controlled', args)
            self.assertEqual(args[args.index('-Target')+1], 'phone')
            self.assertEqual(args[args.index('-OutputRoot')+1], str(self.report.directory.resolve()))
            return real_popen([sys.executable, '-u', '-c', CHILD, self.mode], **kwargs)

        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        stack.enter_context(contextlib.redirect_stdout(self.console))
        stack.enter_context(patch.dict(os.environ, OCR_POWER='1'))
        stack.enter_context(patch('xpower.shutil.which', return_value='powershell.exe'))
        self.launch = stack.enter_context(patch('xpower.sp.Popen', side_effect=launch))
        self.key = stack.enter_context(patch('builtins.input', return_value=''))

    def test_stop_once_and_export(self):
        with xpower.Capture('phone', self.report) as capture:
            self.key.assert_not_called()
            capture.start()
            self.key.assert_called_once()
            self.report.inference(1, '[20/469] avg total=55.2ms det=23.0ms')
            self.report.inference(1, 'done: 469 ok, 0 failed, avg total=55.2ms')
            capture.stop()
            capture.stop()
            self.assertIsNone(capture.proc.poll())
            self.assertNotIn('exporting', self.console.getvalue())
        self.assertEqual(capture.proc.returncode, 0)
        text = self.console.getvalue()
        self.assertEqual(text.count('ENTER to stop'), 1)
        self.assertNotIn('Running for', text)
        self.assertNotIn('baseline', text)
        self.assertEqual(text.count('exporting dubai.db'), 1)
        self.assertIn('20/469 | 55.2 ms/img', text)
        self.assertNotIn('0 failed', text)
        self.assertIn('0 failed', (self.report.directory/'ocr.log').read_text())
        self.assertIn('export complete', text)

    def test_no_phone_clock_blocks_start(self):
        self.mode = 'clock'
        with self.assertRaisesRegex(RuntimeError, 'XPOWER_READY'):
            with xpower.Capture('phone', self.report) as capture:
                capture.start()
        self.key.assert_not_called()
        self.assertIn('phone clock unavailable', (self.report.directory/'capture.log').read_text())

    def test_partial_export_surfaces_error(self):
        self.mode = 'partial'
        with self.assertRaisesRegex(RuntimeError, 'incomplete'):
            with xpower.Capture('phone', self.report) as capture:
                capture.start()
                capture.stop()
        self.assertNotIn('export complete', self.console.getvalue())

    def test_ocr_failure_still_exports(self):
        with self.assertRaisesRegex(ValueError, 'OCR failure'):
            with xpower.Capture('phone', self.report) as capture:
                capture.start()
                raise ValueError('OCR failure')
        self.assertEqual(capture.proc.returncode, 0)

    def test_ocr_only(self):
        with patch.dict(os.environ, OCR_POWER='0'):
            with xpower.Capture('phone', self.report) as capture:
                capture.start()
                capture.stop()
        self.launch.assert_not_called()
