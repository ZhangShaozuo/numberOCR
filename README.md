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
