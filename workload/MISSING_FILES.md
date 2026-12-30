# numberOCR 待补文件

核对基准为 [源工程 ppocr_phone_test](https://github.com/nanciii1229-dev/digital-detect-by-device/tree/ee17d8d2535fd4c5f16e39fc0f0736e467bf812c/ppocr_phone_test)、[源仓库说明](https://github.com/nanciii1229-dev/digital-detect-by-device/blob/ee17d8d2535fd4c5f16e39fc0f0736e467bf812c/README.md) 及 [打包脚本](fill_package.bat)。表中路径均相对于 `workload/`。接收文件后，逐项核对路径和内容，再更新状态。

## 1. 源码、构建脚本与操作说明（原清单 6 项，已补 4 项）

前五项来自命令行工程 `ppocr_ohos`，源仓库的缺件表没有列出这些文件。已有可执行程序时，运行测试不依赖这五项。

| 状态 | 目标路径 | 来源和用途 |
|---|---|---|
| 已补 | [CMakeLists.txt](CMakeLists.txt) | 同名文件，CMake 构建配置 |
| 已补 | [src/main.cpp](src/main.cpp) | 同路径，命令行程序入口 |
| 已补 | [src/phone_rules.h](src/phone_rules.h) | 同路径，号码识别规则 |
| 已补 | [src/digit_rank.h](src/digit_rank.h) | 同路径，数字行排序 |
| 待补 | `scripts/build.bat` | 同路径，鸿蒙编译脚本 |
| 待补 | `orders.txt` | 测试操作说明，需单独提供，打包脚本不会复制 |

### 重新编译前还需核对的依赖

| 状态 | 依赖 | 说明 |
|---|---|---|
| 已补，编译必需 | `third_party/stb_image.h` | `src/main.cpp` 第 31 行无条件引用，CMake 已把 `third_party/` 加入头文件搜索路径。即使开启 TurboJPEG，也需要此头文件。 |
| 构建环境 | 鸿蒙 Native SDK、MindSpore Lite NDK、CMake 3.16+、C++17 | 使用鸿蒙工具链提供的 `mindspore/*.h` 和 `mindspore_lite_ndk`。 |
| 可选 | `third_party/libjpeg-turbo/` 或已编译的 TurboJPEG | 仅当设置 `-DUSE_TURBOJPEG=ON` 时，需要 `third_party/turbo_install/include/turbojpeg.h` 和 `third_party/turbo_install/lib/libturbojpeg.a`。默认走 stb_image。 |

`fill_package.bat` 检测到 `src/batch_hooks.h` 时会保留本工程的共享源码与 CMake 配置，仅复制运行依赖及可用的构建脚本。使用已有可执行程序做测试时，无需上述编译依赖。

**功耗对比**　CMake 默认关闭 `USE_NNRT`。若要测试 NPU，需在配置时传入 `-DUSE_NNRT=ON` 并使用匹配的模型。检查设备运行日志，记录实际执行设备及回退情况。仅开启编译选项不能证明模型已在 NPU 上运行。

## 2. 命令行运行依赖（6 个）

[测试 HAP](../test_hap/README.md) 只需下表的 3 个模型、字表和手机号测试集。HAP 随工程编译原生库，无需 `bin/ppocr_phone`、`scripts/build.bat` 或 `orders.txt`。

下列文件在源仓库中均缺失。程序、模型和字表可从命令行工程复制。表中精确字节数来自打包脚本，只用于初步检查。

| 状态 | 目标路径 | 在 ppocr_ohos 中的路径 | 校验要点 |
|---|---|---|---|
| 待补 | `bin/ppocr_phone` | `build/ppocr_phone` | 鸿蒙 arm64 可执行程序，约 4.8 MB |
| 待补 | `models/det.ms` | `models/det.ms` | 4,239,984 字节 |
| 待补 | `models/rec.ms` | `models/rec.ms` | 4,121,960 字节，避免混用 HAP 的大模型 |
| 待补 | `models/line_cls.ms` | `models/line_cls.ms` | 157,880 字节 |
| 待补 | `models/keys.txt` | `models/ppocr_keys.txt` | 复制时改名，502 字节 |
| 本地补齐 | `data/phone_test.tar` | `phone_test.tar` | 上游标注为 469 张、含真实号码，仅内部使用 |

真实号码测试包、解压后的 `phone_test/`、结果及日志已加入 [.gitignore](../.gitignore)。请在授权的测试电脑上放置数据，不要提交到公开仓库。包内应有 `phone_test/list.txt` 和 `phone_test/imgs/`。

## 3. 已有文件

- `data/idbank_test.tar` 含 16 张模拟号码图片、图片清单和标签。它供原功耗脚本等场景使用，不能直接改名替代手机号测试包。
- `bin/PUT_ppocr_phone_HERE.txt` 和 `models/PUT_MODELS_HERE.txt` 是放置说明。打包脚本在复制程序和模型后会清理它们。
- `run_test.bat` 已采用双回车循环版，保留推理日志和每轮分析。`run_power.bat` 与其手机侧采样、电脑侧分析脚本沿用上游版本。
