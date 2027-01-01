# 光伏电池片组件串焊外观检测系统 V2.1

面向光伏串焊工序的外观缺陷检测上位机：本地图像 / 相机采集帧 → 每 4 帧拼接 → 左旋 90° 横向大图 → **VisionMaster 4.4 算子 SDK 检测** → 缺陷定位、缺陷小图、结果落盘、历史查询、生产走势与通讯回包。

- 版本：V2.1.0（build 20261231）
- 技术栈：C++17 / Qt 6.9.3（MSVC2022 x64）/ VisionMaster 4.4 算子 SDK（`MVDAlgorithmSDK`，GPU）/ TCP Socket
- 检测方案：代码内直接创建并驱动算子（图像增强 → 图像滤波 → 图像二值化 → 矩形检测 → DL 目标检测），**不使用 `.sol` 方案文件**
- 检测模型：最终模型 V6 `Detect_1_2_202612271444533_V6_Nvidia.bin`

---

## 一、目录结构

```
bin/          软件进程与运行环境：sunSun.exe、Qt6 运行库与插件、VC 运行库、
              SunSun.ini、data/1/Detect_1_2_202612271444533_V6_Nvidia.bin
code/         完整 Qt 源码工程（sunSun.pro；mvdalgoengine、detectioncontroller、
              defectpostprocess、commchannel、maininterface、historypage 等）
doc/          技术报告.pptx、测试集回归报告_最终V6.md、测试集回归明细.csv、
              稳定性测试报告_20261231.md（附 stability_20261231/ 原始记录）、
              最终模型_V6_说明.md
res/          结果输出根目录（OK / NG/<缺陷类别> / 渲染 / 拼接 / history / log）
extra/        第三方依赖库备份：VisionMaster 4.4 算子运行时（41 个 DLL + 清单 MANIFEST.txt）
使用说明.txt   操作手册（界面、模式、配置、通讯、结果文件、自测摘要）
```

## 二、运行环境与启动

1. 操作系统：Windows 10 / 11 x64，显示器 1920×1080。
2. 依赖：安装 **VisionMaster 4.4.0**（安装程序将 `…\MVDAlgorithmSDK\Runtime\x64` 与 `…\Applications\PublicFile\x64` 写入系统 PATH）。
3. 推荐硬件：CPU i7 / 16 GB 内存 / NVIDIA RTX 3060（DL 目标检测 GPU 推理）。
4. 启动：双击 `bin/sunSun.exe`。配置集中在 `bin/SunSun.ini`；整个目录可拷贝到其他机器运行（绿色免安装）。
5. 默认账户：`SuperAdmin / admin123`（ALL）、`Engineer01 / engineer123`（Engineer）、`Operator01 / operator123`（Operator）。

常用命令行参数：`--images=<目录>`、`--detect`、`--exit-after`、`--probe=<目录>`、`--offline-probe=<目录>`、`--shots=<目录>`。

## 三、功能一览

| 模块 | 说明 |
|---|---|
| 主界面 | 相机1 / 相机2 双分路；在线 / 离线双模式；拼接大图画布（缩放、1:1、适应、最大化、十字定位线、缺陷框叠加）；序列下拉切换；缺陷列表 10 列 + 缺陷小图三向联动；日志栏级别筛选与展开 |
| 图像配置 | 导入图片 / 导入文件夹（嵌套子文件夹按序读取，按每片帧数 4 成组导入）；在线图像源目录；↻ 重扫 |
| 方案参数配置 | 系统配置五页：系统 / 存图 / 日志 / 方案（模型文件、边缘阈值、滤波尺寸、阈值方式、极性、低阈值，支持重置默认值）/ 通讯 |
| 触发运行 | 手动（离线开始检测 / 停止检测）与通讯触发（TCP 服务端 / 客户端，TRIG）；检测在独立后台线程执行，界面全程可操作 |
| 缺陷输出 | 四类缺陷归一、同位置按优先级去重、逐帧归属；结果按规范写入 `res/`；历史库与 CSV 缺陷明细 |
| 历史查询 | 时间范围 + 四类筛选 + 相机页签；记录表联动拼接图 / 缺陷列表 / 小图；查看详情；数据导出 CSV |
| 生产走势 | 近 24 小时逐小时产量与良率双 Y 轴曲线；检测片数 / OK / NG / 良率 / 平均耗时 |
| 权限管理 | ALL / Engineer / Operator 三级权限；用户增删改、修改密码、切换用户 |
| 数据维护 | 结果图、拼接图、渲染图、日志按保留天数与硬盘剩余空间自动清理 |

详细操作见 `使用说明.txt`。

## 四、检测流程

1. **拼接**：同一序列的 4 帧按顺序纵向拼接，统一高度；左旋 90° 得到横向大图（模型训练口径）。
2. **算子流程**（`code/mvdalgoengine.cpp`，VisionMaster 4.4 `MVDAlgorithmSDK`，GPU）：

| 顺序 | 算子 | 关键参数 |
|---|---|---|
| 1 | 图像源（内存直送 `IMvdImage`，MONO8） | 宽高 = 拼接图尺寸；不落盘临时文件 |
| 2 | 图像增强 `IImageEnhanceTool` | BrightAdjust；Gamma 10.0、BrightGain 8、BrightOffset 8、Contrast 100、Sharpen 3 |
| 3 | 图像滤波 `IImageFilterTool` | 高斯；Kernel 3×3、GaussKernelSize 9 |
| 4 | 图像二值化 `IImageBinaryTool` | 自动 OTSU（Low 200 / High 255）；极性由白到黑 = LessEq(1)、由黑到白 = GreaterEq(0)；NonROIPrcType = 1 |
| 5 | 矩形检测 `IRectangleFindTool` | EdgeType 8；极性 2/1/2/1；KernelSize 5；EdgeStrength 5；Caliper 30；FitInitType 2 / FitFun 2 |
| 6 | DL 目标检测 `ICNNDetectTool` | 输入 = 原图；`SetROI` = 矩形检测结果（中心 / 宽高 / 角度）；MinScore 0.30；MaxObjNum 1000；MaxOverlap 0.50；OrderType 3（Score） |

- 前 4 步仅用于得到矩形框 ROI；DL 输出框坐标仍为原图像素坐标；未检出有效矩形时 DL 回落整图检测并在日志提示。
- 一次 `MvdAlgoEngine::detect()` 跑完整条链；模型切换通过 `LoadModelData` 即时生效。

3. **后处理**（`code/defectpostprocess.h`、`code/defectnames.h`）：
   - 标签归一：碎片→破片，缺焊/少条→焊带缺失，前溜/后溜/溜焊→焊带滑移，偏焊→焊带偏移；
   - 同位置判据：IoU ≥ 0.30 或 小框被大框覆盖 ≥ 60%；
   - 同位置多类只保留优先级最高：**破片 > 焊带缺失 > 焊带滑移 > 焊带偏移**；同类重叠保留置信度更高者；
   - 逐帧归属：输出 `frameIndex / frameName / 帧内像素框(fx,fy,fw,fh)` 与置信度 `score`。

## 五、结果与通讯

**结果图（BMP 无损）**

```
res/OK/<输入图像名>_OK.bmp
res/NG/<缺陷类别>/<输入图像名>_<缺陷类别>.bmp
res/NG/检测异常/<输入图像名>_检测异常.bmp
```

`<输入图像名>` 为序列首帧文件名去扩展名；另有 `res/拼接/*.jpg`、`res/OK|NG/渲染/*.jpg`、`res/history/history.json`、`res/log/*.log`。

**通讯触发（在线模式）**：上位机发送一行触发指令（默认 `TRIG`）→ 按序取 4 帧检测 → 单行文本回包：

| 结果 | 回包 |
|---|---|
| 全部合格 | `OK` |
| 有缺陷 | `NG,类别1,类别2`（按优先级，同类只列一次） |
| 检测异常 | `NG,检测异常` |
| 其他 | `ERROR,原因` |

## 六、构建

依赖 Qt 6.9.3 `msvc2022_64` 与 VisionMaster 4.4 `MVDAlgorithmSDK`（默认根目录 `D:/visionmaster/VisionMaster4.4.0`，可用环境变量 `VM_ROOT` 覆盖）。

```bat
cd code
qmake sunSun.pro -spec win32-msvc "CONFIG+=release"
nmake /f Makefile.Release
```

构建产物 `code/release/sunSun.exe` 复制到 `bin/` 即可运行。源码结构、模块职责与扩展说明见 `code/README.md`。

## 七、自测结果摘要

**1. 测试集全量回归**（最终 exe，V6 模型 + 矩形 ROI；`启智杯/缺陷图1124-1` 全部 89 个 4 帧串号 / 356 帧）

| 真实类别 | 样本数 | 主类别检出 | 未检出(0框) | 仅检为其他类 | 样本级检出率 |
|---|---:|---:|---:|---:|---:|
| 破片 | 40 | 31 | 5 | 4 | 77.5% |
| 焊带缺失 | 16 | 14 | 1 | 1 | 87.5% |
| 焊带滑移 | 12 | 4 | 8 | 0 | 33.3% |
| 焊带偏移 | 21 | 2 | 12 | 7 | 9.5% |
| **合计** | **89** | **51** | **26** | **12** | **57.3%** |

- 缺陷框合计 191 个（破片 64、焊带缺失 50、焊带滑移 13、焊带偏移 8、异物 56）；逐帧归属 191/191，缺失 0；NG 63 例、无缺陷框 26 例。
- 单序列检测耗时：均值 269.2 ms，中位 231.0 ms，P95 434.0 ms，稳态最大 447.0 ms（首例含模型预热 1182.0 ms）。
- 口径：真值取样本目录所属缺陷类别（样本级弱标注）；预测集合包含主类别即计为主类别检出；“异物”为模型附加异常类，仅展示、不计入四类统计。
- 模型验证集（45 图 / 154 框）：IoU0.10 P 78.07% / R 57.79% / F1 66.42；IoU0.50 P 77.27% / R 44.16% / F1 56.20。

**2. OK 样本误检**：`缺陷数据集/OK原图` 8 张完整组件图逐张单图检测，8/8 输出 0 个缺陷框。

**3. 连续运行稳定性**（`doc/稳定性测试报告_20261231.md`）

| 项目 | 结果 |
|---|---|
| 在线 + TCP 通讯连续运行 | 7501 s（2 h 05 min 01 s），5815 次 TRIG，OK 1708 / NG 4107，0 ERROR / 0 超时 / 0 断连 / 0 卡顿 |
| 内存与资源 | RSS 1109 → 1085 MB（峰值 1567 MB）；私有 1731 → 1793 MB；句柄 1656–1671；GPU 约 1.28–1.40 GB；日志错误 0 |
| 回包时延 | 平均 1290 ms，P95 1842 ms，P99 2028 ms，最大 2288 ms |
| 离线整目录批量 | 356 帧 / 89 序列：导入 57 ms，检测 + 落盘 171.1 s，峰值 RSS 5898 MB 后回落约 1 GB，卡顿 0，退出码 0，错误 0 |

## 八、文档索引

| 文件 | 内容 |
|---|---|
| `使用说明.txt` | 操作手册：界面、模式、配置、通讯、结果文件、自测摘要 |
| `doc/技术报告.pptx` | 技术方案：赛题理解、架构、界面、算法、后处理、自测结果、交付物 |
| `doc/测试集回归报告_最终V6.md` | 最终配置全量回归方法、结果表、耗时、OK 误检、模型指标 |
| `doc/测试集回归明细.csv` | 89 个样本逐条明细（预测结果、缺陷框、逐帧归属、耗时） |
| `doc/稳定性测试报告_20261231.md` | 2 小时在线连续测试与离线批量测试报告 |
| `doc/stability_20261231/` | 稳定性测试原始记录（监控 CSV、触发明细、运行日志） |
| `doc/最终模型_V6_说明.md` | V6 模型版本、训练配置与验证指标 |
| `code/README.md` | 源码结构、构建步骤、模块职责与算子实现说明 |
