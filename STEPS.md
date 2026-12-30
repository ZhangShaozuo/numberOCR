> **版本说明**　此文保留上游打包流程及历史示例。当前主入口只支持 `phone_test 1 1`，依赖 Python 3.8+。请按 [当前运行步骤](README.md) 和 [缺件清单](MISSING_FILES.md) 操作。下文示例使用原作者本机路径，部分命令会删除旧文件夹，请勿直接复制执行。

# 操作步骤（端侧号码识别测试包）

本文件分两部分：

- **第一部分：打包**。在开发电脑上做一次，把程序、模型、数据集装进测试包。
- **第二部分：测试**。拿到完整包的人照着做，解压就能用，不用改任何路径。

---

## 第一部分：打包（开发电脑，只做一次）

下面的路径是开发电脑上的实际路径：命令行工程在 `D:\nancy\work\number detect\ppocr_ohos`。

### 1. 下载测试包骨架

下载 `phone_test_kit.zip`。浏览器一般会存到"下载"文件夹（`%USERPROFILE%\Downloads`），也可以存到 `D:\nancy\work\number detect\`，下一步的命令两个地方都会找。

### 2. 解压骨架，把程序、模型、数据集装进去

打开 PowerShell，**整段粘贴**（任何一步出错都会停下来并提示原因，不会继续往下执行）：

```powershell
& {
  $base = "D:\nancy\work\number detect"
  $proj = "$base\ppocr_ohos"
  $zip = Get-ChildItem -LiteralPath $base, "$env:USERPROFILE\Downloads" -Filter "phone_test_kit*.zip" -ErrorAction SilentlyContinue |
         Sort-Object LastWriteTime -Descending | Select-Object -First 1 -ExpandProperty FullName
  if (-not $zip) { Write-Host "找不到 phone_test_kit.zip：请先下载到 下载文件夹 或 $base"; return }
  if (-not (Test-Path -LiteralPath "$proj\build\ppocr_phone")) { Write-Host "找不到 $proj\build\ppocr_phone：先在工程里运行 .\scripts\build.bat"; return }
  Write-Host "使用 $zip"
  Remove-Item -LiteralPath "$base\ppocr_phone_test" -Recurse -Force -ErrorAction SilentlyContinue
  Expand-Archive -LiteralPath $zip -DestinationPath $base -Force
  Set-Location -LiteralPath "$base\ppocr_phone_test"
  cmd /c fill_package.bat "$proj" with_phone
  if ($LASTEXITCODE -ne 0) { Write-Host "打包失败，见上面的提示"; return }
  Get-ChildItem bin, models, data | Format-Table Name, Length
}
```

- 删掉以前生成的旧 `ppocr_phone_test` 文件夹，再重新解压，避免新旧文件混在一起。
- `with_phone` 表示把手机号测试集 `phone_test.tar` 也装进去（**含真实号码**，只能内部使用）。不想带的话，把 `with_phone` 删掉。
- 正常情况下最后显示 `Done.`，再列出文件清单。
- 如果出现 `WARNING: ... expected ...`，说明模型大小不对，先别打包。
- 运行完后，PowerShell 已经停在 `ppocr_phone_test` 文件夹里，可以直接做第 3 步。

### 3. 确认文件齐全

```powershell
dir bin, models, data
```

应该看到这些文件：

| 文件夹 | 文件 |
|---|---|
| `bin` | `ppocr_phone` |
| `models` | `det.ms`（4,239,984 字节）、`rec.ms`（4,121,960）、`line_cls.ms`（157,880）、`keys.txt` |
| `data` | `idbank_test.tar`；带了 `with_phone` 的话还有 `phone_test.tar` |

### 4. 自测一次（连上手机）

```powershell
.\run_test.bat idbank_test 1 1
```

最后打印出汇总表，就说明包是好的。自测结果会写进 `results\` 文件夹，压缩前先清空：

```powershell
Remove-Item .\results\* -Recurse -Force
```

### 5. 压缩成完整包

```powershell
cd "D:\nancy\work\number detect"
Compress-Archive -Path .\ppocr_phone_test -DestinationPath .\ppocr_phone_test_full.zip -Force
```

把生成的 `D:\nancy\work\number detect\ppocr_phone_test_full.zip` 发给接手的人。

---

## 第二部分：测试（任何电脑，解压就能用）

### 1. 准备

| 项目 | 要求 |
|---|---|
| 电脑 | Windows 10 或以上 |
| hdc | 鸿蒙 SDK 自带的命令行工具（在 SDK 的 `toolchains` 文件夹里有 `hdc.exe`）。要么把这个文件夹加到系统 PATH，要么把 `hdc.exe` 复制到 `ppocr_phone_test` 文件夹里。在 cmd 里运行 `hdc -v` 能看到版本号就行 |
| 手机 | 打开开发者模式和 USB 调试，用 USB 线连到电脑。运行 `hdc list targets` 能看到设备号就行 |
| Python 3 | 可选，用来打印汇总表；没有也能测，结果在 `results\` 文件夹里 |

### 2. 解压

把 `ppocr_phone_test_full.zip` 解压到任意位置，进入解压出来的 `ppocr_phone_test` 文件夹，在资源管理器地址栏输入 `cmd` 回车，打开命令行。**下面的命令都在这个文件夹里运行。**

### 3. 测准确率和延时

```
run_test.bat idbank_test 1 1
```

三个参数依次是：测试集、身份证识别（1 开 / 0 关）、银行卡识别（1 开 / 0 关）。

| 想测什么 | 命令 |
|---|---|
| 身份证、银行卡测试集，全部打开 | `run_test.bat idbank_test 1 1` |
| 同一个测试集，只找手机号 | `run_test.bat idbank_test 0 0` |
| 手机号测试集，只找手机号（基准） | `run_test.bat phone_test 0 0` |
| 手机号测试集，全部打开 | `run_test.bat phone_test 1 1` |

脚本会自动完成：推送程序和模型 → 在手机上运行 → 取回结果 → 删除手机上的测试图 → 打印汇总。

- 汇总里有：各阶段平均耗时（检测、行排序、识别、读图解码），找到的号码类型。`idbank_test` 还会按图统计找对、找错、没找到各几张。
- 详细结果在 `results\测试集_id开关_bank开关.jsonl`，一行对应一张图。

### 4. 测功耗

手机连着 USB 时会充电，测出来不准，所以要拔掉 USB 线测。分两步：

**第 1 步：开始**

```
run_power.bat start phone_test 1 1 300
```

四个参数依次是：测试集、身份证开关、银行卡开关、连续识别秒数。要和之前的功耗结果对比，用 `phone_test`；如果包里没有它，就把 `phone_test` 换成 `idbank_test`。

屏幕显示 `UNPLUG the USB cable NOW` 后，**60 秒内拔掉 USB 线**，之后不要碰手机。

**第 2 步：取结果**

大约 9 分钟后（屏幕会提示具体秒数），插回 USB 线，运行：

```
run_power.bat fetch
```

屏幕会打印：空闲功率、识别时功率、算法增加的功率、每张图的耗时和能耗、识别 1000 张约耗电多少。原始数据在 `results\pwr.log` 和 `results\mark.log`。

如果显示 `Test not finished yet`，说明还没测完，再拔掉线等几分钟，然后重新运行 `run_power.bat fetch`。

测功耗之前：
- 关掉自动亮度，把亮度调到固定值；
- 关掉其他应用；
- 把系统的自动锁屏时间调到最长。

### 5. 测试数据

| 测试集 | 张数 | 内容 |
|---|---|---|
| `idbank_test` | 16 | 01–10 是身份证号（打印 5 张、手写 4 张、混合 1 张），11–16 是银行卡号或对公账号。**号码全是按规则编出来的假号码**。标准答案在测试集里的 `labels.tsv` |
| `phone_test` | 469 | 396 张有号码（手机号、座机），73 张没有号码（测多报）。**含真实号码，仅限内部测试，不要外传** |

### 6. 参考结果（LMR-AL10，2026-12-29）

| 项目 | 结果 |
|---|---|
| 每张耗时（phone_test） | 检测+排序+识别 57 ms，加上读图解码约 104 ms；打开身份证/银行卡后不变 |
| 每张耗时（idbank_test） | 约 68 ms |
| 手机号 | 召回 95.7%，无号码图多报 0 |
| 身份证号（idbank_test） | 10 张找对 7 张，找错 0 |
| 银行卡号（idbank_test） | 6 张找对 5 张，找错 0 |
| 功耗（2026-12-23，phone_test） | 识别时比空闲多 1.838 W；每张 0.100 s、0.184 J；1000 张约 0.05 Wh |

### 7. 常见报错

| 报错 | 处理 |
|---|---|
| `'run_test.bat' 不是内部或外部命令` | 没在 `ppocr_phone_test` 文件夹里运行，先进入这个文件夹 |
| 在 PowerShell 里报 `CommandNotFoundException` | PowerShell 里要写成 `.\run_test.bat ...`；或者改用 cmd |
| `hdc not found` | hdc 没加到 PATH，见第 1 步 |
| `No phone connected` | USB 线没连好，或者手机没打开 USB 调试 |
| `Not found: data\phone_test.tar` | 包里没带手机号测试集，改用 `idbank_test` |
| `OH_AI_ModelBuildFromFile(...) failed` | 模型文件不对或者不完整，联系打包的人重新打包 |
| `Result NOT fetched` | 往上翻看手机上运行时的报错，把整段输出发给开发 |
| `Python not found` | 只是没打印汇总，测试已经完成，结果在 `results\` 里 |
| 功耗测试开始后显示 `already running` | 上一次功耗测试还在跑，或者中途被打断了。确认手机上没有测试在跑（等 10 分钟以上），再运行 `hdc shell "rm -rf /data/local/tmp/ppocr/pwr_lock"`，然后重新开始 |

注意：`pwr_test.sh` 不要用记事本打开后保存，会改坏换行符，导致手机上运行失败。
