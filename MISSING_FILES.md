# numberOCR 待补文件

核对基准为 [源工程 ppocr_phone_test](https://github.com/nanciii1229-dev/digital-detect-by-device/tree/ee17d8d2535fd4c5f16e39fc0f0736e467bf812c/ppocr_phone_test)、[源仓库说明](https://github.com/nanciii1229-dev/digital-detect-by-device/blob/ee17d8d2535fd4c5f16e39fc0f0736e467bf812c/README.md) 及 [打包脚本](fill_package.bat)。表中路径均相对于 numberOCR 根目录。接收文件后，逐项核对路径和内容，再更新状态。

## 1. 待提供的源码、构建脚本与说明（6 个）

前五项来自命令行工程 `ppocr_ohos`，源仓库的缺件表没有列出这些文件。已有可执行程序时，运行测试不依赖这五项。

| 状态 | 目标路径 | 来源和用途 |
|---|---|---|
| 待补 | `CMakeLists.txt` | 同名文件，CMake 构建配置 |
| 待补 | `src/main.cpp` | 同路径，命令行程序入口 |
| 待补 | `src/phone_rules.h` | 同路径，号码识别规则 |
| 待补 | `src/digit_rank.h` | 同路径，数字行排序 |
| 待补 | `scripts/build.bat` | 同路径，鸿蒙编译脚本 |
| 待补 | `orders.txt` | 测试操作说明，需单独提供，打包脚本不会复制 |

打包脚本会递归复制整个 `src/`，排除 `*.bak` 和 `*.orig`。收到源码后还需核对实际引用的头文件。上游说明另提到可选的 `third_party/libjpeg-turbo/`，缺少时会使用通用解码，可能影响读图耗时。

## 2. 主入口运行依赖（6 个）

下列文件在源仓库中均缺失。程序、模型和字表可从命令行工程复制。表中精确字节数来自打包脚本，只用于初步检查。

| 状态 | 目标路径 | 在 ppocr_ohos 中的路径 | 校验要点 |
|---|---|---|---|
| 待补 | `bin/ppocr_phone` | `build/ppocr_phone` | 鸿蒙 arm64 可执行程序，约 4.8 MB |
| 待补 | `models/det.ms` | `models/det.ms` | 4,239,984 字节 |
| 待补 | `models/rec.ms` | `models/rec.ms` | 4,121,960 字节，避免混用 HAP 的大模型 |
| 待补 | `models/line_cls.ms` | `models/line_cls.ms` | 157,880 字节 |
| 待补 | `models/keys.txt` | `models/ppocr_keys.txt` | 复制时改名，502 字节 |
| 本地补齐 | `data/phone_test.tar` | `phone_test.tar` | 上游标注为 469 张、含真实号码，仅内部使用 |

真实号码测试包、解压后的 `phone_test/`、结果及日志已加入 [.gitignore](.gitignore)。请在授权的测试电脑上放置数据，不要提交到公开仓库。包内应有 `phone_test/list.txt` 和 `phone_test/imgs/`。

## 3. 已有文件

- `data/idbank_test.tar` 含 16 张模拟号码图片、图片清单和标签。它供原功耗脚本等场景使用，不能直接改名替代手机号测试包。
- `bin/PUT_ppocr_phone_HERE.txt` 和 `models/PUT_MODELS_HERE.txt` 是放置说明。打包脚本在复制程序和模型后会清理它们。
- `run_test.bat` 已采用双回车循环版，保留推理日志和每轮分析。`run_power.bat` 与其手机侧采样、电脑侧分析脚本沿用上游版本。
