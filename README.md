# numberOCR

在鸿蒙手机上对图片进行离线号码识别。测试用例固定为 `phone_test 1 1`，同时启用手机号、身份证号和银行卡号识别。当前仓库提供工程源码，使用前需要本地构建、签名并准备测试数据。

| 目录 | 内容 | 入口 |
|---|---|---|
| [workload](workload/) | C++ 负载、原命令行测试包、分析脚本、模拟号码样本 | [原命令行入口](workload/run_test.bat) |
| [test_hap](test_hap/) | DevEco Studio Stage 工程、空白页面、系统服务、Native 桥接和 HDC 控制脚本 | [HAP 测试指南](test_hap/README.md) |

## 用 HAP 测试

保留两个目录的相邻位置。用 DevEco Studio 打开 `test_hap`，配置系统 API SDK 和系统应用调试签名，安装到已授权的测试手机。模型、字表和手机号测试集按[清单](workload/MISSING_FILES.md)放到本机的 `workload` 目录。HAP 将同一份 C++ 负载编入 `libocr.so`，不需要命令行可执行文件。

在仓库根目录打开 PowerShell，执行以下命令。

```powershell
.\test_hap\run_test.bat phone_test 1 1
```

空白页启动后，脚本准备测试数据。等电脑显示 `READY`，待功耗稳定后按 Enter，通过 `OcrServiceExtensionAbility` 开始循环。再次按 Enter 请求停止。进度和统计只在电脑显示。结果保存于 `test_hap/results/`。

**系统权限**　默认服务需要系统应用资格。纯后台模式使用 `--headless`。普通调试签名请按[测试指南](test_hap/README.md)生成独立的前台版本。两种运行方式应分组记录功耗。

**数据边界**　真实号码、模型和签名材料只在授权环境中使用。禁止将包含真实号码的日志、测试图片、结果或签名配置提交到本仓库。

## XPower 联动采集

两个入口默认使用 [Capture-XPower.ps1](workload/Capture-XPower.ps1) 和 [xpower.py](workload/xpower.py)。请将两个目录一起更新，电脑需有 Python 3.8+ 和 Windows PowerShell 5.1 或 PowerShell 7。只需启动对应的 BAT，保持一台授权的手机连接 HDC。选择命令行负载时，在仓库根执行 `.\workload\run_test.bat phone_test 1 1`。

1. 脚本准备数据并检查手机时间，启动前不导出数据库。等显示 `READY`，让手机温度和负载稳定。
2. 第一次按 Enter，脚本读取手机时间，随即启动循环推理。控制台按实际处理进度更新，完成每轮后显示图片数、命中情况和耗时。完整日志保存在电脑上。
3. 第二次按 Enter，同时请求记录手机结束时间和停止推理。停止后只从手机取回一次 `dubai.db`，不取备份、HiLog 和数据库附属文件。等导出完成再断开 HDC，无需第三次回车。

结果位于所选入口的 `results/` 下。最后一轮完整结果为 `phone_test_id1_bank1_*.jsonl`。同名目录含 `ocr.log`（原始推理日志、每轮完整统计）、`capture.log`（采集输出）及 `PowerTest_*/`。

| PowerTest 下的文件 | 内容 |
|---|---|
| `time.txt` | 手机记录的开始和停止请求时间、间隔及快照时间 |
| `end/dubai.db` | 测试结束后导出的唯一一份 XPower 数据库 |
| `hdc.log` | 采集过程的 HDC 命令与返回结果 |

**测量口径**　XPower 脚本保留原有数据，导出快照并标记时间，不直接计算瓦数或单张能耗。分析时按 `time.txt` 中的推理请求区间筛选。数据库可能包含测试窗口外的记录。若手机仍有未并入主库的 SQLite 日志，单独复制主库可能缺少最新记录。手机时间来自 HDC 执行 `date` 的时刻，和首尾图片处理有调度延迟。HAP 在图片之间响应停止。

**权限与排查**　手机需允许 HDC 读取 `/data/service/el2/100/xpower/dubai.db`。脚本在测试结束时才尝试读取数据库。若导出不完整，检查 `capture.log`、`time.txt`、`hdc.log`，脚本会返回失败状态。数据库和日志可能含设备及个人信息，仅在授权环境中保存，切勿上传。

只运行 OCR 时，可在当前 PowerShell 窗口设置 `$env:OCR_POWER='0'`，照常执行 BAT。执行 `Remove-Item Env:OCR_POWER` 即可恢复默认联动。单独运行采集脚本仍支持 `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\workload\Capture-XPower.ps1`，此时需手动启动被测操作，仍会导出测试前后两份数据库、备份及 HiLog。
