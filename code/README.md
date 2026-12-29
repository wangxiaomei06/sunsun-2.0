# sunSun 2.0 源码说明（纯算子 SDK，无 .sol）

Qt 6.9.3 / MSVC 2022 x64 Release；界面与 V1.6 相同，检测引擎替换为海康 `MVDAlgorithmSDK` 算子 SDK 直接调用。

- 运行包：`../bin/sunSun.exe`；构建产物：`release/sunSun.exe`（构建后可覆盖到 `bin/`）
- 依赖：VisionMaster 4.4 已安装（`MVDAlgorithmSDK/Includes`、`Libraries/x64/{Algorithms,Common}`、运行时在系统 PATH）；默认 `VM_ROOT=D:/visionmaster/VisionMaster4.4.0`

## 构建

```bat
qmake sunSun.pro -spec win32-msvc "CONFIG+=release"
nmake /f Makefile.Release
```

`.pro` 调整：
- 移除 Platform SDK（`iMVS-6000PlatformSDK`）与 `vmsolutionengine.cpp/.h`
- 新增 `mvdalgoengine.cpp/.h`
- 链接算子 SDK：`MVDCNNDetectCpp` `MVDImageFilterCpp` `MVDImageBinaryCpp` `MVDRectangleFindCpp` `MVDImageCpp` `MVDShapeCpp`
- 资源/图标规则同 V1.6（`uiassets.qrc` 改动需手动重跑 `rcc`）

## 2.0 改动文件

| 文件 | 说明 |
|---|---|
| `mvdalgoengine.h/.cpp`（新增） | 纯算子 SDK 引擎：创建 图像滤波/图像二值化/矩形检测/DL目标检测(GPU) 四个算子；内存直送图像；`LoadModelData` 加载暂定 V6 `_Nvidia.bin`；`MinScore`/`MaxObjNum=1000`；视觉参数读写；`detect()` 一次跑完 滤波→二值化→矩形检测→DL目标检测 |
| `detectioncontroller.h/.cpp` | 引擎类型换成 `MvdAlgoEngine`；`loadSolution` 不再读 .sol（仅初始化+加载模型）；`runOnce` 删除三级取数降级与临时 BMP 往返，改单次 `detect()` |
| `mainwindow.cpp` | 去掉 `001.sol`/`vm/solutionPath` 解析，状态栏显示「算法状态：纯算子SDK · 模型文件名」 |
| `sunSun.pro` | 改为链接 MVDAlgorithmSDK，源文件列表更新 |
| `../bin/SunSun.ini` | 移除 `[vm]` 段，其余配置键不变 |

## 流程（与 001.sol 内启用模块及连线一致）

```
QImage(横向拼接大图, Gray8)
  └─ IMvdImage.InitImage(MONO8) + 逐行拷贝                 （图像源1，原图）
      ├─ IImageEnhanceTool.Run()     BrightAdjust(4) / Sharpen3 / Contrast100 / Gamma10 / Gain8 / Offset8
      ├─ IImageFilterTool.Run()      Gaussian / Kernel 3x3 / GaussKernelSize=9 / Edeg*=0
      ├─ IImageBinaryTool.Run()      OTSU / Low=200 / High=255 / CompareType / NonROI=Src
      ├─ IRectangleFindTool.Run()    EdgeType8 / 极性 2-1-2-1 / EdgeStrength5 / Kernel5 / Caliper30 / 拟合参数 → rect
      └─ ICNNDetectTool.Run()        输入=图像源原图；SetROI(矩形框 cx,cy,w,h,angle)；
                                     MinScore0.3 / MaxObjNum1000 / MaxOverlap0.3 / OrderType3 → detections
```

- 前 4 步只为得到矩形框（ROI）；DL 仅检测原图中该矩形框框选区域（对应 sol：`1.InImage←2.Image`、`1.roi*←6.Rect*`）。
- 矩形检测 status=0（未检出矩形）时 DL 回落整图 ROI 并记警告日志。

## 已知差异

- 算子 SDK `ICNNDetectTool` 默认 `MaxObjNum=1`、`MaxOverlap=0.5`；已按 001.sol 显式设 `MaxObjNum=1000`、`MaxOverlap=0.3`。T1 去重仍在（同位置按优先级保留最高）。
- 算子 `ImageBinary` 极性通过 `CompareType` 写入（v1 口径：由白到黑→LessEq(1)，由黑到白→GreaterEq(0)），见 ../README.md 第九节。
- 拼接（`stitcher.cpp`）与 90° 旋转（`QTransform`）仍在应用层，未迁入 SDK。

## 2.1 优化（T1–T4）

- `defectpostprocess.h`（新增）：`defectPriority()`、`defectBoxesOverlap()`、`mergeDefectsByPriority()`、`sortedUniqueDefectClasses()`；`mvdalgoengine.cpp` 的 `detect()` 在返回前按 破片>焊带缺失>焊带滑移>焊带偏移 合并重叠框。
- `detectioncontroller.cpp`：新增 `assignFrameInfo()` 把横向拼接图框逆变换到原始帧（左旋/右旋/不旋转三种）；`stitchFrames()` 回传 `FrameMeta` 布局；落盘按 `输入图像名_缺陷名称.bmp` 命名（`PieceResult::inputName`）。
- `vmtypes.h`：`DetectionBox` 增加 `frameIndex/frameName/frameBox`。
- `historystore.*`：`HistoryDefect` 增加 `score/frame/frameName/frameBox`，JSON 键 `frame/frameName/fx/fy/fw/fh`，CSV 缺陷明细尾部追加 6 列。
- `maininterface.*`：`SeqView` 增加置信度/帧字段并入库；`performDetection()` 每次触发重扫在线图像源；`finishDetection()` 生成通讯回包 `m_lastCommReply`。
- `mainwindow.*`：通讯触发改为等 `detectionFinished` 后回包；忙/只读直接回 `ERROR,...`。

## 2.1 优化（T1–T4）

- `defectpostprocess.h`（新增）：`defectPriority()`、`defectBoxesOverlap()`、`mergeDefectsByPriority()`、`sortedUniqueDefectClasses()`；`mvdalgoengine.cpp` 的 `detect()` 在返回前按 破片>焊带缺失>焊带滑移>焊带偏移 合并重叠框。
- `detectioncontroller.cpp`：新增 `assignFrameInfo()` 把横向拼接图框逆变换到原始帧（左旋/右旋/不旋转三种）；`stitchFrames()` 回传 `FrameMeta` 布局；落盘按 `输入图像名_缺陷名称.bmp` 命名（`PieceResult::inputName`）。
- `vmtypes.h`：`DetectionBox` 增加 `frameIndex/frameName/frameBox`。
- `historystore.*`：`HistoryDefect` 增加 `score/frame/frameName/frameBox`，JSON 键 `frame/frameName/fx/fy/fw/fh`，CSV 缺陷明细尾部追加 6 列。
- `maininterface.*`：`SeqView` 增加置信度/帧字段并入库；`performDetection()` 每次触发重扫在线图像源；`finishDetection()` 生成通讯回包 `m_lastCommReply`。
- `mainwindow.*`：通讯触发改为等 `detectionFinished` 后回包；忙/只读直接回 `ERROR,...`。

## 2.2 优化（T6 / T7 评估 / T4 清理）

- `maininterface.h/.cpp`：`scanOnlineCaptureFrames()` 统一定位在线图像源；`m_vmReloadButton` 接通 `reloadOnlineImageSource()`；`refreshImageSourceStatus()` 统一渲染「图像源」徽标（在线帧数/本地张数/算法未就绪/等待采集）；`setCameraStatus/setSolutionStatus` 改为只记录状态；`refitOnlineCanvasIfIdle()`。
- `systemconfigdialog.cpp`：采集帧目录标签「图像源目录」；方案页提示改「检测算子」口径。
- `mainwindow.cpp`：`runStartupCleanup()` 增加 `res/拼接` 按 `max(okDays,ngDays)` 清理并纳入磁盘不足清单；`commSettingsChanged` 后调用 `reloadOnlineImageSource()`。
- T7 评估（不改代码）：`ImageStitchCpp` 需标定 Pattern（0x80100004）；`ImageAffineTransformCpp` 无旋转；平台 `GetGeometricTransformToolInstance` 脱离方案挂起 → 拼接/旋转保留 `stitcher.cpp` + `QTransform`。

## 2026-12-27 修正（流程顺序 + DL ROI）

- `mvdalgoengine.cpp::detect()`：阶段顺序改为 `图像增强 → 图像滤波 → 图像二值化 → 矩形检测`（与 001.sol 的 `VmServer.xml` 连线一致）。
- 矩形结果仅在 `GetStatus()!=0` 时记为有效（`hasRect`）；DL 用 `CreateRectangleInstance(rect中心/宽高)` + `SetAngle` 构造 `IMvdRectangleF` 作为 `SetROI`，Run 结束/异常均释放；无有效矩形时 `SetROI(nullptr)` 整图并记警告。
- `mvdalgoengine.h` 顶部流程注释与 `moduleSummary()`/启动日志同步更新。

## 2026-12-27 离线导入嵌套文件夹（按序读取）

- `imagebrowser.cpp`：新增 `collectImageDirGroups()` 递归扫描目录树（文件按 `QCollator` 自然排序，子目录按名称自然排序后递归）；`addPaths()` 对嵌套目录按子文件夹顺序展平，每个子文件夹按 `detect/framesPerStitch` 校验张数（默认 4），不等于的跳过并提示；平铺目录保持旧行为。
- `appendPath()`：去重改为同相机按 canonical 路径；去掉跨目录同名文件去重（嵌套数据集不同子文件夹存在同名帧，必须保留）。
- `m_lastDir` 记录所选根目录。

## 2026-12-27 模型切换为暂定 V6

- `detectioncontroller.cpp` `loadSolutionImpl`：configured `detect/modelPath` 有效则用；否则优先 `data/1/Detect_1_2_202612271444533_V6_Nvidia.bin`，再兜底 `data/1/*_Nvidia.bin`。
- `bin/data/1/` 换为 V6 `Detect_1_2_202612271444533_V6_Nvidia.bin`；`SunSun.ini` `detect/modelPath` 同步；`systemconfigdialog.cpp` 提示文案同步。
- 按《最终模型 V6 说明》部署参数：`MaxOverlap`（NMS IoU）由 sol 时期的 0.3 改为 0.50；`MinScore` 保持 0.30。

## 2026-12-29 相机页签 UI 修正

- `theme.h`：`#cameraTabs` 去掉容器底色/边框/圆角（改透明无边框），避免压缩 QTabBar 内容区导致切图裁切与双边框；切图资源 `ui_res/tab_cam*.png` 不变。

## 2026-12-29 相机页签 UI 修正

- `theme.h`：`#cameraTabs` 去掉容器底色/边框/圆角（改透明无边框），避免压缩 QTabBar 内容区导致切图裁切与双边框；切图资源 `ui_res/tab_cam*.png` 不变。
