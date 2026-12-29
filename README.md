# 光伏组件串焊外观检测系统 v2.0（纯算子 SDK · 不使用 .sol 方案文件）

面向光伏串焊工序的外观缺陷检测上位机：本地/采集帧 → 每 4 帧拼接 → 左旋 90° 成横向大图 → **纯算子 SDK 检测** → 缺陷落盘、列表/小图联动展示，含历史查询、生产走势、系统配置与用户权限。

- 版本：2.0（2026-12-26 初版；2026-12-29 完成界面/交互最终统一，见第十四节），基于 V1.6 交付包改造
- **核心变更：不再加载任何 VisionMaster 方案文件（`bin/001.sol` 已删除）**，检测流程改用海康 `MVDAlgorithmSDK`（算子 SDK，C++ 接口）在代码中直接创建并驱动算子
- 运行环境：Windows 10/11 x64，需安装 VisionMaster 4.4（MVDAlgorithmSDK 运行时位于安装目录 `…/MVDAlgorithmSDK/Runtime/x64`，VM 安装程序已写入系统 PATH）；GPU RTX3060

---

## 一、运行

1. 双击 `bin/sunSun.exe`（或命令行进入 `bin/` 后执行 `sunSun.exe`）。
2. 不再读取 `SunSun.ini` 的 `vm/solutionPath`，也不再需要 `001.sol`；首次启动按 `detect/modelPath` 加载模型（当前暂定最终模型 **V6**，默认相对 exe：`data/1/Detect_1_2_202612271444533_V6_Nvidia.bin`）。
3. 默认账号：`SuperAdmin / admin123`、`Engineer01 / engineer123`、`Operator01 / operator123`（与 V1.6 相同）。
4. 常用启动参数与 V1.6 一致：`--images=<目录>`、`--detect`、`--probe=<目录>`、`--shots=<目录>`、`--exit-after`。

## 二、目录

```
bin/          可执行文件、Qt 依赖、SunSun.ini、data/1 模型（暂定 V6；已无 001.sol）
code/         完整 Qt 源码（含新增 mvdalgoengine.cpp/.h，已移除 vmsolutionengine.*）
extra/        第三方依赖库（V1 VM 运行库；纯算子 SDK 运行时依赖已安装 VM 的 PATH）
res/          检测结果输出根目录（首次运行自动写入）
doc/          技术报告
使用说明.txt   操作手册（V1.6 界面说明仍适用；顶部已加 2.0 变更说明）
```

## 三、纯算子 SDK 检测流程（对应 V1 的 001.sol 模块）

`code/mvdalgoengine.cpp` 内直接创建并驱动算子（`MVDAlgorithmSDK`，GPU 平台）：

| 顺序 | 001.sol 中的模块（V1） | 2.0 算子 SDK 实现 | 关键参数 |
|---|---|---|---|
| 1 | 图像源1 | 内存直送 `IMvdImage`（`InitImage(MONO8)` 逐行拷贝，不落盘临时 BMP） | 宽高 / 8 位灰度 |
| 2 | 图像增强1 | `IImageEnhanceTool`（`ImageEnhanceCpp.h`） | `EnhanceType=4(BrightAdjust)`、`SharpenKernelSize=3`、`SharpenFactor=0`、`ContrastFactor=100`、`GammaVal=10.0`、`BrightGain=8`、`BrightOffset=8` |
| 3 | 图像滤波1 | `IImageFilterTool`（`ImageFilterCpp.h`） | `FilterType=1`、`KernelWidth/KernelHeight` ←「滤波尺寸」、`GaussKernelSize=9`、`Edeg*Threshold=0` |
| 4 | 图像二值化1 | `IImageBinaryTool`（`ImageBinaryCpp.h`） | `BinaryType`（固定=1 / 自动OTSU=4 / 均值=2）←「阈值方式」、`LowThreshold` ←「低阈值」、`HighThreshold=255`、`CompareType` ←「极性」、`NonROIPrcType=1` |
| 5 | 矩形检测1 | `IRectangleFindTool`（`RectangleFindCpp.h`） | `EdgeType=8`、极性 2/1/2/1、`EdgeStrength=5` ←「边缘阈值」、`KernelSize=5` 等 15 项；结果 `rect/rectStatus`（0=失败 1=成功）作为 DL 的 ROI |
| 6 | DL目标检测G1 | `ICNNDetectTool`（`CNNDetectCpp.h`，`MVD_PLATFORM_GPU`） | 输入=**图像源原图**；`SetROI(IMvdRectangleF)` = 矩形检测1 结果的中心/宽高/角度（未检出矩形时 `SetROI(nullptr)` 整图并记警告）；`LoadModelData(_Nvidia.bin)`、`MinScore=0.3`、`MaxObjNum=1000`、`MaxOverlap=0.5`（按《最终模型 V6 说明》NMS IoU 0.50；sol 旧 V4 为 0.3）、`OrderType=3(Score)` |

- 执行顺序严格按 `001.sol` 的 `VmServer.xml` 连线：`图像源1(2)→图像增强1(5)→图像滤波1(0)→图像二值化1(4)→矩形检测1(6)→DL目标检测G1(1)`。
- **前 4 步只为得到矩形框及位置**；DL 的 `InImage` 订阅图像源原图（`2.Image`），`roicenterx/roicentery/roiwidth/roiheight/roiangle` 订阅矩形检测1（`6.Rect*`），即**最终目标检测范围为原图中该矩形框框选的位置**；框坐标仍为原图像素坐标系。
- 不再有 V1 的「三级取数降级（feed=3/0/2）」与每片写临时 BMP 再读回的往返；一次 `MvdAlgoEngine::detect()` 跑完整条链。
- 模型切换：`DetectionController::applyModelPath()` → `MvdAlgoEngine::setDetectModelPath()` 直接 `LoadModelData`，无需重启。
- 视觉参数：系统配置「方案」页 5 项映射到上述算子；极性写 `ImageBinary` 的 `CompareType`（由白到黑=LessEq(1)，由黑到白=GreaterEq(0)，与 v1 平台模块口径一致）。全部算子参数默认值已于 2026-12-27 与 001.sol 逐项核对，见第九节。

## 四、构建（Qt 6.9.3 + MSVC 2022 x64）

依赖：Qt 6.9.3 `msvc2022_64`；VisionMaster 4.4 `MVDAlgorithmSDK`（默认根目录 `D:/visionmaster/VisionMaster4.4.0`，可用环境变量 `VM_ROOT` 覆盖）。

```bat
qmake sunSun.pro -spec win32-msvc "CONFIG+=release"
nmake /f Makefile.Release
```

链接库（见 `sunSun.pro`）：`MVDCNNDetectCpp.lib`、`MVDImageFilterCpp.lib`、`MVDImageBinaryCpp.lib`、`MVDRectangleFindCpp.lib`、`MVDImageCpp.lib`、`MVDShapeCpp.lib`（不使用 Platform SDK 的 `iMVS-6000PlatformSDK.lib`）。
资源（`uiassets.qrc` / `ui_res`）若有改动需重跑 `rcc`（同 V1.6 说明）。

## 五、验收记录（2026-12-26，样本 `缺陷图/破片/49`，4 帧）

- 启动日志：`纯算子 SDK 引擎就绪：图像滤波 → 图像二值化 → 矩形检测 → DL目标检测（GPU，MaxObjNum=1000，不使用 .sol 方案文件）`；`DL 模型已加载：Detect_1_2_202612011941327_V4_Nvidia.bin（57.7 MB）`。
- `--probe` 输出（2.0 初版记录；2.2 参数对齐后为 2 框、稳定约 1.0 s，见第九节）：`3 个缺陷框（破片 64.6%，焊带缺失 42.2%，焊带缺失 30.2%），耗时 915.1 ms`；界面 `rows=3`、结果图/历史/CSV 正常落盘。
- 对照 V1.6（同一批帧）：V1 为 2 框（破片 64.6%，焊带缺失 42.2%），耗时约 1425–1530 ms；2.0 首框与次框置信度逐一对应，另外多出 1 个低置信度同类重叠框（0.3023，中心 x≈8285，与 0.4221 框重叠），原因是算子 NMS/MaxOverlap 行为与平台模块略有差异，留待后续「同位置按优先级去重」一并处理。
- 界面截图自测通过：状态栏显示 `算法状态：● 纯算子SDK · Detect_…_V4_Nvidia.bin`；系统配置「方案」页回读 `5 / 3 / 自动阈值 / 由黑到白 / 200`。

## 六、与 V1.6 的差异 / 已知限制

1. 删除 `bin/001.sol` 与 `vmsolutionengine.*`，引擎换成 `mvdalgoengine.*`；`SunSun.ini` 去掉 `[vm]` 段。
2. （已修正）视觉参数「极性」已映射到算子 `CompareType`，见第九节。
3. 缺陷后处理（同位置多类按优先级只保留最高、同类重叠框合并）尚未加入 —— 下一步 T1。
4. 逐帧归属输出、通讯触发真实回包、`res` 命名对齐细则 —— 对应后续 T2/T3/T4。
5. 拼接与 90° 旋转仍在 `detectioncontroller` 内用 Qt 完成（`stitcher.cpp`/`QTransform`），未迁入算子 SDK（后续 T7）。

## 七、2.1 优化（T1–T4，2026-12-26）

| 任务 | 内容 | 落点 |
|---|---|---|
| T1 | 同位置多缺陷按 `破片>焊带缺失>焊带滑移>焊带偏移` 仅保留最高；同类重叠重复框合并（IoU≥0.30 或包含≥0.60） | `defectpostprocess.h`、`mvdalgoengine.cpp::detect()` |
| T2 | 缺陷逐帧归属：按横向拼接图↔纵向拼接坐标逆变换定位帧，输出 `frameIndex/frameName/frameBox`（原始竖拍像素框）；日志带「（帧N）」 | `detectioncontroller.cpp::assignFrameInfo()`、`vmtypes.h`、`historystore.*`、CSV 缺陷明细追加「所属帧/帧文件/帧内X/Y/W/H」 |
| T3 | 通讯触发闭环：等检测结束后回真实结果 `OK` / `NG,类别1,类别2` / `NG,检测异常` / `ERROR,原因`；在线图像源每次触发重扫 `online/captureDir` | `mainwindow.cpp::triggerDetectionFromComm()`、`maininterface.cpp` |
| T4 | 结果图对齐细则：`res/OK/<输入图像名>_OK.bmp`、`res/NG/<缺陷类别>/<输入图像名>_<缺陷类别>.bmp`（BMP 无损；输入图像名=该序列首帧去扩展名）；`检测异常` 归 `res/NG/检测异常/` | `detectioncontroller.cpp::runOnce()` 落盘段 |

验证（样本 `破片/49`）：
- `--probe`：`同位置缺陷去重：3 → 2 个缺陷框`；`2 个缺陷框（破片 64.6%（帧1），焊带缺失 42.2%（帧3）），耗时 921.6 ms`；`rows=2 [破片|焊带缺失]`；`res/NG/破片/11-24-02-46-58-707_(Camera2)_(49)_破片.bmp`、`res/NG/焊带缺失/…_焊带缺失.bmp` 生成；历史 JSON 含 `score/frame/frameName/fx/fy/fw/fh`。
- 通讯实测（`comm/mode=1` 端口 8123，`captureDir` 指向 4 帧样本）：发 `TRIG` 后 1.74 s 收到 `NG,破片,焊带缺失`（不再触发即回固定 OK）。
- 界面截图自测 27 张正常；`SunSun.ini` 默认 `comm/mode=0`、`online/captureDir=` 已还原。

## 八、2.2 优化与验证（2026-12-26，T4 清理 / T6 / T7 评估 / 测试集回归）

### T6 图像源配置与刷新入口
- 系统配置 →「通讯」页：采集帧目录（`online/captureDir`，即在线模拟相机图像源目录）可浏览选择并保存；「方案」页保留模型文件与 5 项视觉参数，提示文案改为「检测算子」口径。
- 主界面左上「图像源」徽标统一显示：`图像源：在线 N 帧 / 目录无帧 / 等待采集`、`图像源：本地 N 张 / 未导入`、`图像源：算法未就绪`；悬停显示目录/相机状态。
- 徽标右侧 **↻ 按钮已接通**：在线模式重扫 `captureDir` 并刷新画布；离线模式刷新本地图像列表状态；保存通讯/图像源配置后自动重扫。
- 在线图像源扫描逻辑统一为 `scanOnlineCaptureFrames()`（`performDetection()` 与 ↻ 共用）；`res/拼接` 纳入启动清理。

### T4 清理策略验证
- `runStartupCleanup()` 新增 `res/拼接` 清理：按 `max(okDays, ngDays)` 保留，并计入磁盘不足时的按最旧删除清单；结果图（OK、NG/<类别>、检测异常、渲染）仍按原配置天数与磁盘空间清理。
- 实测：放入超期 `res/OK/old_ok.bmp`、`res/NG/破片/old_ng.bmp`、`res/拼接/old_stitched.jpg` 与期内文件各若干，启动后日志「启动清理：结果图 3 张」，仅超期 3 张被删、期内 2 张保留。

### T7 拼接/90° 旋转迁 SDK 评估（实测后保留应用层）
- 算子 SDK 图像拼接 `ImageStitchCpp`：`Run()` 报 `0x80100004 Input pattern is required`（必须先有标定板/模型 Pattern），不具备「已知偏移直接纵向硬拼接」接口。
- 算子 SDK 仿射 `ImageAffineTransformCpp`：参数仅插值/扩充/缩放比例(`Scale`/`Aspect`)，无 90° 旋转；`ImageMirrorCpp` 仅水平/垂直镜像。
- 平台 SDK `GetGeometricTransformToolInstance("…")` 脱离已加载方案直接调用时挂起（无方案上下文不可用）。
- 结论：拼接（`stitcher.cpp`）与左旋 90°（`QTransform`）**保留应用层实现**；代码注释/本节保留评估依据，若后续获取带几何变换模块的方案环境再评估迁移。

### 测试集全量回归（`doc/测试集回归明细.csv`）
- 样本源：`启智杯/缺陷图1124-1/缺陷图`；仅使用 **4 帧** 目录，排除 2 个 5 帧异常目录（`焊带滑移/2072`、`破片/2079`）与 `渲染图/`（0 帧）。
- 结果（参数对齐后复测）：**87/87 全部正常完成，0 异常/0 崩溃**；判定 NG 63 例 / OK 24 例；缺陷框合计 **177** 个（输出类别：焊带缺失 79、破片 65、异物 20、焊带偏移 3）；**逐帧归属缺失 0 例**。
- 按样本目录的有检出例数：破片 36/39、焊带缺失 12/16、焊带滑移 7/11、焊带偏移 8/21（部分样本模型输出类别与目录名不一致，属 V4 模型召回/分类能力，非流程故障）。
- 耗时（参数对齐后重跑）：单序列均值 **1005.3 ms**，中位 1016 ms，标准差 90.8 ms（873–1621 ms；最高值来自首轮冷启动，其余 86 例集中在 873–1188 ms）。
- 回归时临时关闭存图（避免 87×30 MB 级 BMP 占盘），测后已恢复 `SunSun.ini` 默认（四开关 true）并清理运行产物。

### 打包
- 交付压缩包：`启智杯队-光伏组件串焊外观检测-20261226-V2.1.zip`（放在本目录 `sunsun-2.0/` 根下，每次更新覆盖旧包；包内为 `bin/ code/ doc/ extra/ res/` + README/使用说明），`doc/` 含更新后的《技术报告.pptx》与本回归明细。

## 九、SDK 参数与 001.sol 一致性核对（2026-12-27，平台 SDK 回读实测）

核对方法：用平台 SDK 加载原始 `001.sol` 回读各模块真实参数（`probe9`），再逐项用算子 `SetRunParam/GetRunParam` 验证可写入且回读一致（`probe12`），最后写入 `MvdAlgoEngine::initialize()` 默认值。

| 模块 | 参数项 | 001.sol 实际值 | 算子 SDK 默认 | 核对前 v2 | 现 v2（与 sol 对齐） |
|---|---|---|---|---|---|
| 图像滤波1 | FilterType | 1 高斯 | 1 高斯 | 未显式写(同默认) | 1 ✓ |
| | KernelWidth / KernelHeight | 3 / 3 | 3 / 3 | 3 / 3 ✓ | 3 / 3 ✓ |
| | GaussKernelSize | **9** | 3 | 3（误跟滤波尺寸）✗ | **9** ✓（滤波尺寸只改 KW/KH，同 v1） |
| | EdegLow / EdegHigh | 0 / 0 | 0 / 0 | 同默认 | 0 / 0 ✓ |
| 图像二值化1 | BinaryType | 4 大津(OTSU) | 1 硬阈值 | 4（阈值方式=自动）✓ | 4 ✓ |
| | LowThreshold / HighThreshold | 200 / 255 | 128 / 255 | 200 / 未写(默认255) | 200 / 255 ✓ |
| | KernelWidth/Height/Gauss | 3 / 3 / 3 | 3 / 3 / 3 | 同默认 | 同默认 ✓ |
| | CompareType（极性） | **3 NotEqual** | 0 GreaterEq | 未写 ✗ | 初始 3 ✓；保存配置按 v1 口径 由白到黑→1(LessEq) / 由黑到白→0(GreaterEq) |
| | ThresholdOffset / NonROIPrcType | 0 / **1 Src** | 0 / 0 Zero | 未写 ✗ | 0 / **1** ✓ |
| 图像增强1 | 是否执行 | sol 连线 图像源1→图像增强1→图像滤波1 | — | **未实现** ✗ | 新增 `ImageEnhanceTool` 阶段（sol 真实顺序：增强在滤波前，2026-12-27 修正）✓ |
| | EnhanceType | 4 BrightAdjust | 4 | — | 4 ✓ |
| | SharpenStrength / SharpenKernelSize | 0 / 3 | SharpenFactor=0 / 3 | — | 0 / 3 ✓（算子键名 SharpenFactor） |
| | ContrastFactor / GammaVal | 100 / **10.0** | 100 / 1 | — | 100 / **10.0** ✓ |
| | BrightGain / BrightOffset | **8 / 8** | 0 / 0 | — | **8 / 8** ✓ |
| 矩形检测1 | EdgeType | **8 Farthest** | 1 Widest | 未写 ✗ | **8** ✓ |
| | EdgeUp/LeftPolarity | 2（白到黑） | 3（两种） | 未写 ✗ | 2 / 2 ✓ |
| | EdgeDown/RightPolarity | 1（黑到白） | 3（两种） | 未写 ✗ | 1 / 1 ✓ |
| | EdgeStrength | 5 | 5 | 5 ✓ | 5 ✓（受「边缘阈值」覆盖） |
| | KernelSize | **5** | 2 | 未写 ✗ | **5** ✓ |
| | CaliperNum / ProjectLen / IdeaW,H / RejectNum / RejectDist | 30 / 5 / 10,10 / 0 / 5 | 同 sol | 同默认 | ✓ |
| | FitInitType / FitFun | 2 LLS / 2 Huber | 2 / 2 | 同默认 | ✓ |
| DL目标检测G1 | 模型文件 | sol 内为空；v1 运行时加载 `_Nvidia.bin` | — | 加载 V4 `_Nvidia.bin` | 暂定 **V6** `Detect_1_2_202612271444533_V6_Nvidia.bin` ✓ |
| | 检测范围(ROI) | sol 订阅：`roicenterx/y/roiwidth/roiheight/roiangle` ← 矩形检测1 `Rect*` | — | 整图 `SetROI(nullptr)` ✗ | **`SetROI(IMvdRectangleF)` = 矩形框**；未检出矩形(status=0)回落整图并记警告 ✓（2026-12-27 修正） |
| | MinScore | 0.3 | 0.5 | 0.3 ✓ | 0.3 ✓（受 detect/minScore 覆盖） |
| | MaxObjNum | **1000** | **1** | 1000 ✓ | 1000 ✓ |
| | MaxOverlap | **0.3** | 0.5 | 未写 ✗ | 先按 sol 设 0.3 ✓；**2026-12-27 按《最终模型 V6 说明》部署参数改为 0.50**（见第十二节） |
| | OrderType(Sort) | 3 Score | 3 Score | 同默认 | 3 ✓ |
| | Angle/Width/Height/Area/WHRatio 筛选、DiffClassNMS、OutRoiFilter、RoiFromModel、CutViaROI | 全部关闭 | 全部 false | 同默认 | ✓ |
| | MinEdgeScore | 1.0 | 无此键（平台模块独有） | — | 不可设（不影响本模型输出） |
| 图像源1 | ImageSourceType / PixelFormat | 1 本地图 / 1 MONO8 | — | 内存直送 MONO8 | 与 v1 运行时(强制 SDK 供图+SetImageData)等效 ✓ |
| | StitchEnable / StitchHeight | 0 / 2000 | — | 应用层拼接 | 源端拼接均关闭 ✓ |
| 其他 sol 模块 | 条件检测1 / 通信管理1 / 全局触发1 / 流程通信 / GlobalScript | 存在 | — | 未迁移 | v1 程序也未读取其输出（判定与通讯走应用层），v2 同口径；划片拆分2/形态学/高精度匹配等仅在 UiParamData 残留引用、sol 模块清单不存在 |

### 修正后的行为影响
- **MaxOverlap 0.5→0.3**：`破片/49` 不再出现 0.3023 重复重叠框，算子层直接输出 2 框（破片 64.6%·帧1、焊带缺失 42.2%·帧3），与 sol 版一致；T1 去重保留为保险。
- **新增图像增强阶段**：稳定耗时约 0.99–1.04 s（与修正前同一量级，增强阶段开销约几十毫秒；首跑冷启动偶见 1.6–1.8 s）。单样本 `破片/49` 稳定输出 2 框，与 sol 版一致。
- **极性已生效**：通过 `CompareType` 写入，配置页「极性」不再是只读显示项。

## 十、2026-12-27 修正：流程顺序 + DL 矩形 ROI

- **流程顺序**：由 `001.sol` 的 `VmServer.xml` `ModuleCommonConnect` 确认真实链路为 `图像源1 → 图像增强1 → 图像滤波1 → 图像二值化1 → 矩形检测1 → DL目标检测G1`；此前 2.0 引擎写成 `滤波→二值化→增强→矩形`，已改为 `增强→滤波→二值化→矩形`。
- **DL 检测范围**：此前 DL 用 `SetROI(nullptr)` 整图检测；按 sol 订阅关系改为 `SetROI(矩形检测1结果)`（`CreateRectangleInstance(cx,cy,w,h)` + `SetAngle`，Run 后释放），输入仍为图像源原图。矩形检测未成功（`rectStatus==0`）时回落整图并输出警告日志「矩形检测未得到有效矩形框…DL 按整图 ROI 检测」。
- **验证（单样本 `破片/49`，未跑全量）**：`--probe` 输出 2 框 `破片 64.6%（帧1）`、`焊带缺失 42.2%（帧3）`，耗时约 1.1–1.5 s；与修正前类别/置信度/帧归属一致，说明两个缺陷均落在矩形 ROI 内且输出坐标仍为原图坐标。日志新增 `DL 目标检测 ROI = 矩形框：中心(6561.2,975.5) 尺寸 11439.1×1465.9 角度 -0.02°（原图坐标系）` 便于现场核对。
- 独立小 Demo `D:/Users/LEGION/Desktop/mvd_sdk_demo/` 同步实现了该链路（预处理→矩形 ROI→原图 DL），可见 ROI 裁剪图与绿框 ROI 叠加图。

## 十一、2026-12-27 离线导入文件夹支持嵌套（按序读取子文件夹）

- **需求**：离线模式「导入文件夹」所选目录可能是多层嵌套（如 `缺陷图1124-1/缺陷图/<缺陷类别>/<串号>/*.bmp`），需按序遍历每个子文件夹的图片。
- **实现**（`code/imagebrowser.cpp` `addPaths()` + `collectImageDirGroups()`）：
  - 递归扫描目录树：当前目录的直接图片按文件名自然排序（`QCollator` 数字模式，`2` 在 `10` 前），再按名称自然排序递归子文件夹；最终按「子文件夹顺序 → 子文件夹内文件名」依次入列。
  - **嵌套模式**（有图片的目录不只有所选根目录）：每个子文件夹视为一条检测序列，**仅导入图片数等于 `detect/framesPerStitch`（默认 4）的子文件夹**；其余（如 5 张的分类错误目录、`渲染图` 12 张 jpg）跳过，并在日志/提示中列出跳过名称与张数。这样展平后的帧列表与检测分批（每 4 帧一片）严格对齐，不会跨子文件夹混拼。
  - **平铺目录**（所选目录本身直接放图片、无含图子文件夹）：保持旧行为，全部按文件名自然排序导入、不校验张数。
  - 去重由「同相机下同名文件也不重复」改为**同一相机下按完整路径去重**：不同子文件夹的同名帧（嵌套数据集常见）都会保留，避免漏帧导致分组错位；重复导入同一目录仍只保留一份。
  - 「下次打开位置」记录为所选根目录（不再跳到最深层子目录）。
- **验证**（定向测试，未跑全量）：
  - 构造 `类别A/{1,2,3_bad5,渲染图}`（1、2 各 4 张且**文件名完全相同**；3_bad5 5 张；渲染图 12 张 jpg）：日志 `已导入 8 张图像到相机1：按序读取 2 个子文件夹，跳过 2 个图片数≠4 的子文件夹（类别A/3_bad5(5张)、类别A/渲染图(12张)）` → 同名跨目录均保留、无效目录被跳过。
  - 真实类别目录 `缺陷图/焊带滑移`（12 个串号子文件夹 + `渲染图`）：日志 `已导入 48 张图像到相机1：按序读取 12 个子文件夹，跳过 1 个图片数≠4 的子文件夹（渲染图(12张)）`；`--probe` 输出 `共 48 帧 → 12 片`，12 条序列均为 4 帧，验证按子文件夹分组对齐。

## 十二、2026-12-27 最终模型暂定 V6

- 最终模型文件暂定：`Detect_1_2_202612271444533_V6_Nvidia.bin`（源目录 `启智杯/shuju/最终模型_V6/` 与 `目标检测1.2/data/1/`，60,508,694 字节，MD5 `fb0e5706ef91548a7c22fc4d508e8718`，SHA256 `effd2770…`）。
- 已替换：`bin/data/1/` 只保留该 V6 `_Nvidia.bin`（移除旧 V4 `.bin/.mvbonnx` 与旧模型元数据目录）；`SunSun.ini` `detect/modelPath=data/1/Detect_1_2_202612271444533_V6_Nvidia.bin`；`detectioncontroller.cpp` 回退默认改为 V6，并在 `data/1` 无 V6 时兜底取任意 `*_Nvidia.bin`（后续再换暂定模型无需改代码）。
- 系统配置「方案」页模型提示改为「当前 V6」；独立小 Demo（`mvd_sdk_demo`）同步切换该 V6 模型并重编。
- 单样本复测（`破片/49`，4 帧，按矩形 ROI）：`2 个缺陷框（破片 80.1%（帧1），焊带滑移（后）40.6%（帧2）），耗时约 1.2–1.4 s`；日志 `DL 模型已加载：Detect_1_2_202612271444533_V6_Nvidia.bin（57.7 MB）`、`DL 目标检测 ROI = 矩形框…`。结果与 V4 不同（V4 为 破片 64.6% / 焊带缺失 42.2%），属模型版本差异；`焊带滑移（后）` 经 `defectnames.h` 归一为「焊带滑移」入库。
- **最终模型说明**（副本 `doc/最终模型_V6_说明.md`，源目录 `启智杯/shuju/最终模型_V6/`）：
  - 模型版本 V6 / 1.52266（训练任务 `1_2_202612271444533`，2026-12-27 14:44~15:26，4608×640 / bs 2 / lr 0.0001 / 40 轮）；训练集 256 图 / 540 框，val 45 图 / 154 框。
  - 测试指标 IoU0.10：**P 78.07% / R 57.79% / F1 66.42**（TP 89/154，预测 114）；IoU0.50：**P 77.27% / R 44.16% / F1 56.20**（TP 68/154，预测 88）；训练集 P 94.48% / R 98.33%；GPU 单图推理 84 ms。
  - **部署参数：conf 0.30（低于 0.30 会被钳制）、NMS IoU 0.50（验收双记 IoU 0.50 + 0.10）**。对应本程序 `MinScore=0.3`、`MaxOverlap=0.5`（已由 sol 时期的 0.3 调整，单样本结果不变）。
  - 源目录含 `.mvbonnx` 与 `_Nvidia.bin` 两份（MD5 与 `目标检测1.2/data/1` 一致：bin `fb0e5706…`、mvbonnx `37738ada…`）；本包 `bin/data/1/` 只需运行时使用的 `_Nvidia.bin`。
- 既往 87 样本全量回归数据为 V4 + 整图 ROI 时期结果，V6 未做全量重评。

## 十三、2026-12-29 相机1/相机2 页签 UI 修正（对齐 Pixso）

- 现象：主界面左上「相机1 / 相机2」页签出现双边框、选中态边缘错位/裁切（相机1 内侧多一圈亮线）。
- 原因：`theme.h` 的 `#cameraTabs` 容器额外设了 `background:#2A2E36; border:1px solid #4A4F57; border-radius:2px;`；而页签切图本身（`ui_res/tab_cam1_*.png` / `tab_cam2_*.png`，80×32，含边框、渐变、圆角与上下 2px 透明留白）已完整实现 Pixso 设计。容器 1px 边框把 160×32 内容区压成 158×30，80×32 页签被裁切并与切图边框叠加。
- 修改：`code/theme.h` `#cameraTabs` 改为 `background: transparent; border: none; border-radius: 0;`；页签切图/尺寸/主界面与历史页共用样式不变。
- 验证：重新编译后 `--shots` 主界面截图核对：两个页签各 80px 宽、高 28px 内容（上下 2px 透明）居中贴合，未选中态 `#32363D` 底 + `#575966` 1px 边框 + 灰字，选中态 `#5F6672→#555B66` 渐变 + 白字，无重影/无双边框/无裁切；历史查询页同款页签同步生效。
- 注：Pixso 连接器本次已授权连接，但当前会话启动早于授权、未注入 Pixso MCP 工具；本次按提供的 Pixso 导出图 `主界面tab.png` 与仓库内切图逐像素核对完成。

## 十四、2026-12-29 界面与交互最终统一（对照 Pixso 设计稿）

本轮把主界面、历史查询页、弹窗与控件细节统一到设计稿最终口径，并补上交互与界面流畅度：

1. **相机1/相机2 页签**：改用自绘 `CameraTabBar`（`widgets.h/.cpp`，160×28），不再使用 `tab_cam*.png` 切图。
   - 底 `#32363D`、1px 描边 `#575966`；两个 80×28 页签等高、左右紧贴零间距（整数像素 `fillRect` 绘制，不做半像素圆角）；
   - 选中半区竖向渐变 `#606773→#555B66`、白字半粗 14px；未选 `#ADAFB4` 常规 14px；
   - 五态：常态 / 悬停（文字 `#FF9233`+整格淡亮）/ 按下（文字 `#FF7500`+淡亮，松开同格才切换，滑出释放取消）/ 选中 / 禁用（整体 40% 透明且忽略鼠标）；
   - 主界面与历史查询页共用同一控件。
2. **顶栏 Logo**：左上角 Logo 换为设计稿导出的 `logo.png`（`ui_res/logo.png`，2x 按 54×54 绘制）；**历史查询页左上角不显示 Logo**（保留 54px 占位，标题仍对齐 x=70）；关于弹窗 Logo 同步换图。
3. **下拉框右下角展开小三角**：`LightCombo` 统一在控件右下角绘制 8×8 小三角（导出角标 `combo_tri.png`，`#89898C`，距右/下各 5px）。在线/离线模式下拉、序列下拉、历史时间范围下拉全部改用 `LightCombo`，移除原 `▾` 文字角标；浅色弹窗下拉列表选项文字加深为 `#333333`（白底 `#FFFFFF`，选中 `#F5E4D8`）。
4. **「上一张 / 下一张」控件**：按设计稿 `18:8009` 层次重构为 `StripNavButton`：外层 156×28 内并排两个 74×28 按钮（间距 8）；底 `#4D535E`、描边 `#505563`、圆角 2；左按钮 = 左箭头图标（`nav_prev.png`）+「上一张」，右按钮 =「下一张」+ 右箭头图标（`nav_next.png`）；文字 Microsoft YaHei UI 12px `#D9D9D9`；悬停/按下/禁用各有反馈。
5. **历史查询页对齐设计稿 3.1**：
   - 删除「关键字」输入框；
   - 查询行按设计坐标重排：`时间范围`（fs14 白字）→ 选择器 112×32（`#32363D/#575966`，文字 fs13 `#D9D9D9`）→ 日期区间 360×32（导出日历图标 `cal_date.png` 24×24、起止各 142 宽、fs12 `#D9D9D9`）→ 留白 85 → `搜索` 80×32 → `数据导出` 100×32；
   - 相机页签移出查询条，固定在右列顶部 40 高 `#30333B` 通栏灰带内（灰带与画布紧贴、无空隙）；
   - 主体改为网格布局，左列 : 右列 = 44 : 56（设计稿 842 : 1068）；筛选条高 56、`#272A30` 底 + `#575966` 描边、`筛选选项` fs14 白字、复选框 fs12 `#D9D9D9`、「崩边（0）」全角括号。
6. **水平滑动条 `PillScrollBar`**：设计稿 pill 样式，高 20 条带，外胶囊 `#2E3139`（122×14 圆角 7）+ 内条 `#474B54`（8 高圆角 4）。
   - 接入三处：离线模式本地图像缩略图条下方、主界面缺陷图像区下方、历史查询缺陷图像区下方；
   - 控件横向撑满容器，滑块可从容器最左滑到最右（可拖拽、可点击轨道定位）；
   - 有内容溢出时滑块按 `可见量/总量` 缩短（最小 40）并联动翻页/横向滚动；无图或内容未溢出时保持 122 宽、仍可自由左右滑移（仅视觉移动，不发翻页信号）；
   - 本地图像条空态由 `EmptySlotBackdrop` 撑满整排空槽（5 个完整槽 + 第 6 个贴边裁切）；默认停靠在容器左起约 30% 处。
7. **表格竖向滚动条背景改白**：`QScrollBar:vertical/horizontal` 背景及 `add-page/sub-page` 设为 `#FFFFFF`，消除未设色区域出现的 Qt 棋盘格纹（滑块仍为 `#4A525E`）。
8. **日志条**：高度 32→39，`日志信息` 14px `#D9D9D9`、x=20；右侧展开按钮改为 `QToolButton` + 导出箭头 `log_arrow.png`（24×24），点击展开/收起日志表，展开后图标旋转 180°。
9. **悬停提示与关于弹窗**：`QToolTip` 改为深色圆角气泡（底 `#232831`、字 `#F2F5FA`、描边 `#4A5362`、内边距 `6px 10px`、12px）；方案页链式按钮提示文案改为「重置为默认值」；关于弹窗版本信息改为 `版本信息 V2.0.0 (build 20261229)`。
10. **检测期间界面流畅**：检测全流程仍在独立 `detection-worker` 线程执行（`DetectionController::runAsync` 投递、`runFinished` 排队回主线程）；本轮进一步减少主线程负担：
    - `HistoryStore::appendBatch()`：同一相机的全部序列一次排序、一次落盘、一次 `changed()`；
    - 历史页不可见时只置脏标记 `m_historyDirty`，切到历史查询（`navigateTo(1)`）时才 `reload()`；
    - 关于/历史/工具栏等重活不再随检测回调在后台重复执行。

新增资源文件（`code/ui_res/`，均已登记 `uiassets.qrc`）：`logo.png`、`combo_tri.png`、`nav_prev.png`、`nav_next.png`、`cal_date.png`、`log_arrow.png`。
