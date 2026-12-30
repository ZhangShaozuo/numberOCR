import { UIAbility, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { Runner } from '../Runner';

export default class EntryAbility extends UIAbility {
  private runner: Runner = new Runner();

  onWindowStageCreate(stage: window.WindowStage): void {
    stage.loadContent('pages/Index').catch(() => {
      console.error('Cannot open blank test page');
    });
  }

  onCreate(want: Want): void {
    this.handle(want);
  }

  onNewWant(want: Want): void {
    this.handle(want);
  }

  private handle(want: Want): void {
    // Explicit fallback for a public SDK build. A normal launcher tap just shows black.
    if (want.parameters?.['mode'] === 'ui') {
      this.runner.begin(this.context.getApplicationContext().filesDir, want, () => {
        console.info('Foreground OCR session ended');
      });
    }
  }

  onDestroy(): void {
    this.runner.cancel();
  }
}
