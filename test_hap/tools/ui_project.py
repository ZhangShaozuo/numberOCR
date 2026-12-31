"""Create a separate public-SDK project next to test_hap. Never edit the service project."""
import json
import shutil
from pathlib import Path

def generate(src, dest):
    shutil.copytree(src, dest, ignore=shutil.ignore_patterns(
        'results', '__pycache__', '.idea', '.hvigor', '.cxx', 'build', 'oh_modules', '*.p12', '*.p7b', '*.cer',
        '*.jks', '*.keystore', 'local.properties', 'signingConfigs', 'oh-package-lock.json5'))
    main = dest / 'entry/src/main'
    p = main / 'module.json5'
    cfg = json.loads(p.read_text(encoding='utf-8'))
    del cfg['module']['extensionAbilities']
    p.write_text(json.dumps(cfg, indent=2), encoding='utf-8')
    (main / 'ets/service/OcrServiceExtensionAbility.ets').unlink()

if __name__ == '__main__':
    src = Path(__file__).resolve().parents[1]
    dest = src.parent / 'test_hap_ui'
    if dest.exists():
        raise SystemExit('Move the previous test_hap_ui aside before generating a new copy.')
    generate(src, dest)
    print('Open in DevEco Studio:', dest)
