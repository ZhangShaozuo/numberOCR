import { Want } from '@kit.AbilityKit';
import ocr from 'libocr.so';

// A Want carries an opaque session ID only. Model and output paths are fixed by the app.
export class Runner {
  private path: string = '';

  begin(files: string, want: Want, finish: () => void): void {
    const key = want.parameters?.['session'];
    if (this.path.length > 0) {
      return;
    }
    if (typeof key !== 'string' || !/^[a-f0-9]{32}$/.test(key)) {
      finish();
      return;
    }
    this.path = files + '/ocr_' + key;
    ocr.start(this.path).then((ok: boolean) => {
      this.path = '';
      if (!ok) {
        console.error('OCR session failed. Check the debug sandbox and event log.');
      }
      finish();
    }).catch(() => {
      this.path = '';
      console.error('OCR native worker failed');
      finish();
    });
  }

  cancel(): void {
    if (this.path.length > 0) {
      ocr.stop(this.path);
    }
  }
}
