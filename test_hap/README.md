# numberOCR 测试 HAP

## 选择运行方式

| PC 入口参数 | 手机显示 | 谁启动推理 | 所需环境 |
|---|---|---|---|
| 默认 | 一张静态黑色空白页 | 第一次 Enter 由 HDC 显式启动 OcrServiceExtensionAbility | 系统应用调试签名、系统 API SDK |
| `--headless` | 不加载页面，保留系统原画面 | HDC 直接唤起服务准备沙箱，第一次 Enter 再次下发推理请求 | 同上 |
| `--ui` | 静态黑色空白页 | 前台 EntryAbility 接收请求 | 可使用下方的普通 SDK 版本 |

系统服务使用 Stage 的 [ServiceExtensionAbility](https://gitee.com/openharmony/docs/blob/master/zh-cn/application-dev/reference/apis-ability-kit/js-apis-app-ability-serviceExtensionAbility-sys.md)。普通三方应用不能自定义此系统服务。仅配置 `exported` 或修改权限声明无法获得系统应用资格。该测试应用只用于受控调试设备，不配置开机自启、网络权限或后台保活。

默认模式先启动页面进程，推理从服务的 `onRequest` 进入，未声明独立进程。要验证由服务直接拉起应用进程，先退出该测试应用，然后选 `--headless`。因为 HDC 访问沙箱需要应用已启动，脚本在传输前就会启动对应组件，第一次 Enter 记录手机时间并启动推理。需要单独记录冷启动时，请将采集起点提前到执行 PC 脚本之前。

## 一次性构建

1. 保持 `workload/` 与 `test_hap/` 并列。使用包含 Native 工具链、MindSpore Lite NDK、系统 API 的 DevEco Studio 环境，工程面向 arm64-v8a，兼容版本设置为 HarmonyOS 5.0.3（API 15）。在开发环境中确认系统签名和调试能力可同时使用。
2. 打开 `test_hap/`，完成 Sync 和 OHPM 依赖同步。若签名绑定特定包名，调整 `AppScope/app.json5` 的 `bundleName`，PC 脚本读取同一个值。保持该文件为标准 JSON。
3. 在 Project Structure 的 Signing Configs 选择测试设备适用的系统应用调试签名。签名配置仅保留在本机，尤其注意不要提交 IDE 对 `build-profile.json5` 写入的证书路径和口令。
4. 在 DevEco Studio 选择 entry、default、debug，执行 Build Hap(s)。常见输出为 `entry/build/default/outputs/default/entry-default-signed.hap`。通过 IDE 安装，或将实际签名包路径传给 `--install`。
5. CMake 直接引用相邻目录的 [main.cpp](../workload/src/main.cpp)。使用 `-O2`，默认请求 NNRt，启用失败时需检查日志。单独出现 “NNRt(NPU) device added” 只表明加入设备选项，无法证明所有算子均在 NPU 上执行。需要 CPU 对照时改 `entry/build-profile.json5` 中的 `-DUSE_NNRT=OFF` 后重新构建。

### 只有普通应用调试签名

在仓库根目录执行以下命令。脚本将复制一份不注册系统服务、也不包含系统服务源码的本地工程。建议在填写签名配置前生成。目标已存在时不会覆盖。

```powershell
python .\test_hap\tools\ui_project.py
```

打开生成的 `test_hap_ui/`，使用普通 SDK 和本机调试签名构建安装。然后在该目录执行 `.\run_test.bat phone_test 1 1 --ui`。不会自动将系统服务启动失败降级成前台执行。前台模式保持应用可见。切回系统版时请确认当前安装的是对应的签名包。

## 准备输入并运行

电脑需安装 Python 3.8+，将 `python.exe`、新版 `hdc.exe` 加入 PATH。手机开启开发者模式和调试授权，保持解锁，确认 `hdc list targets` 只有一台设备。使用支持 [HDC -b 调试沙箱](https://developer.huawei.com/consumer/cn/doc/harmonyos-guides/hdc/) 的设备及调试签名。

| 本机路径（相对仓库根） | 用途 |
|---|---|
| `workload/models/det.ms` | 检测 |
| `workload/models/rec.ms` | 识别 |
| `workload/models/line_cls.ms` | 号码行分类 |
| `workload/models/keys.txt` | 匹配的字表 |
| `workload/data/phone_test.tar` | 包内有 `phone_test/list.txt`，每行如 `imgs/a.jpg`。仅支持单层 imgs，JPEG、PNG 或 BMP |

在 `test_hap/` 中选择一个命令。已安装时省略安装参数。

```powershell
.\run_test.bat phone_test 1 1 --install .\entry\build\default\outputs\default\entry-default-signed.hap
.\run_test.bat phone_test 1 1
.\run_test.bat phone_test 1 1 --headless
```

1. 电脑在临时目录校验清单和图片，逐文件推送到应用的 `files/ocr_<随机会话号>/`。准备时间不计入推理。纯后台模式准备窗口为 15 分钟。
2. 默认启用 [XPower 联动采集](../README.md#xpower-联动采集)，需 PowerShell 5.1+ 及设备读取权限。准备数据并检查手机时间后显示 `READY`。第一次 Enter 记录手机开始时间，随后发出 [aa start](https://developer.huawei.com/consumer/cn/doc/harmonyos-guides/aa-tool/) 命令。服务只接受指定格式的会话号，且该会话必须已在调试沙箱创建一次性 `armed` 文件。单独点图标只能显示黑色空白页。
3. Native 异步任务在工作线程循环执行与命令行一致的参数。每轮重新加载模型，使用首图预热 3 次，按清单识别。每 20 张及末张成功处理时打印阶段耗时，完成整轮后原子发布 JSONL。PC 显示实时进度和每轮一行统计，完整推理日志及 `analyze_phone_out.py` 报告保存在本次结果目录的 `ocr.log`。
4. 第二次 Enter 请求记录手机结束时间，同时由 HDC 写入本次会话的 `STOP` 文件。程序在图片之间检查停止条件，丢弃未完成轮次。收到 `STOPPED` 后仅导出一次数据库到本次结果目录的 `PowerTest_*/end/dubai.db`，再清理本次沙箱目录。最后一轮完整结果位于 `results/phone_test_id1_bank1_*.jsonl`。若首轮未完成则无结果文件。
5. 空白页本身不更新，没有文字、进度条或动画。页面可在停止后保留以便再次测基线。纯后台模式由电脑在取回结果后通知服务结束。

## 功耗与失败处理

- 在测试全程保持 HDC 连接。电池侧测量优先使用无线 HDC，先确认设备未充电。固定屏幕内容、亮度、刷新率、温度及连接方式。黑色页面仍有屏幕功耗，系统栏及通知也可能影响数值。
- 脚本导出 XPower 数据并记录请求时间，需另行分析耗电量。记录 HAP 签名类型、运行方式、是否开启 NNRt、绑核日志、模型版本、测量时段及处理张数。HAP 进程常驻，每轮重新创建模型，线程池、进程启动与缓存行为可能不同于命令行。
- 默认每 2 秒通过 HDC 读取一次会话日志，`--poll 5` 可降低读取频率。文件回传和日志本身有开销。四轮结果积压时暂停继续推理，积压超过 120 秒退出。断连时不能保证立即停止，重连后检查设备。
- 如果 `aa start` 失败，检查已安装包、bundleName、系统应用资格、调试证书和服务注册。若 `hdc -b` 失败，核对应用是否已启动、当前用户和 SDK 版本，详见[华为调试沙箱说明](https://developer.huawei.com/consumer/cn/doc/harmonyos-guides/ide-device-file-explorer/)。
- HDC 中断时可能留有测试图片。只对测试包执行 `hdc shell aa force-stop com.example.numberocr`（包名如已修改请替换），确认进程结束后按控制台列出的命令清理那次随机会话目录。不要删除整个应用数据目录。

## 主机回归

在 Linux 上安装 Python 3 和 g++，从仓库根执行 `python3 -m unittest discover -s test_hap/tests -v`。测试替身仅用于验证参数、启停、文件读写和轮次控制，未链接到 HAP。真机验收应核对 READY 前无识别、日志轮次、结果行数、停止及清理，并与相同模型和数据的命令行结果做对照。
