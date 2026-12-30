import { ServiceExtensionAbility, Want } from '@kit.AbilityKit';
import { Runner } from '../Runner';

export default class OcrServiceExtensionAbility extends ServiceExtensionAbility {
  private runner: Runner = new Runner();
  private session: string = '';
  private running: boolean = false;
  private timer: number = -1;

  private close(): void {
    clearTimeout(this.timer);
    this.context.terminateSelf().catch(() => {
      console.error('Unable to terminate OCR service');
    });
  }

  private expireAfter(ms: number): void {
    clearTimeout(this.timer);
    this.timer = setTimeout(() => { this.close(); }, ms);
  }

  onRequest(want: Want, startId: number): void {
    const id = want.parameters?.['session'];
    const mode = want.parameters?.['mode'];
    if (typeof id !== 'string' || !/^[a-f0-9]{32}$/.test(id)) {
      if (this.session === '') {
        this.close();
      }
      return;
    }
    if (this.session !== '' && this.session !== id) {
      return;
    }
    if (this.running) {
      if (mode === 'stop') {
        this.runner.cancel();
      }
      return;
    }
    if (mode === 'finish' || mode === 'stop') {
      this.close();
      return;
    }
    if (mode === 'prepare') {
      // HDC -b requires the debug app to be running even when no page is opened.
      this.session = id;
      this.expireAfter(900000);
      return;
    }
    clearTimeout(this.timer);
    const keepForFetch = this.session !== '';
    this.session = id;
    this.running = true;
    this.runner.begin(this.context.getApplicationContext().filesDir, want, () => {
      this.running = false;
      if (keepForFetch) {
        this.expireAfter(120000);
      } else {
        this.close();
      }
    });
  }

  onDestroy(): void {
    clearTimeout(this.timer);
    this.runner.cancel();
  }
}
