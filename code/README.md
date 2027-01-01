# sunSun V2.1 源码说明

C++17 / Qt 6.9.3（MSVC 2022 x64 Release）/ VisionMaster 4.4 算子 SDK（`MVDAlgorithmSDK`，GPU）。
检测引擎在代码中直接创建并驱动算子，不读取 `.sol` 方案文件。

- 运行包：`../bin/sunSun.exe`；构建产物：`release/sunSun.exe`（构建后复制到 `../bin/`）
- SDK 依赖：VisionMaster 4.4 已安装（`MVDAlgorithmSDK/Includes`、`MVDAlgorithmSDK/Libraries/x64/{Algorithms,Common}`，运行时目录在系统 PATH）；默认 `VM_ROOT = D:/visionmaster/VisionMaster4.4.0`

## 构建

```bat
qmake sunSun.pro -spec win32-msvc "CONFIG+=release"
nmake /f Makefile.Release
```

- 链接算子库：`MVDCNNDetectCpp`、`MVDImageEnhanceCpp`、`MVDImageFilterCpp`、`MVDImageBinaryCpp`、`MVDRectangleFindCpp`、`MVDImageCpp`、`MVDShapeCpp`。
- 资源改动后重跑 `rcc`（`uiassets.qrc` 已登记 `ui_res/` 下切图与图标）。
- 源码 UTF-8；`.pro` 中 `msvc: QMAKE_CXXFLAGS += /utf-8`。
- MVD 头文件为 GBK 编码，包含处使用 `#pragma warning(disable:4828)`。

## 源文件结构

| 文件 | 职责 |
|---|---|
| `main.cpp` | 程序入口、参数解析、启动清理、命令行自测入口（`--images/--detect/--probe/--offline-probe/--shots/--exit-after`） |
| `mainwindow.h/.cpp` | 无边框主窗口、顶部导航、页面切换、通讯触发调度、启动清理 |
| `maininterface.h/.cpp` | 主界面：在线/离线模式、相机1/2 分路、导入与扫描、拼接画布、缺陷列表/小图、结果展示、历史入库、结果落盘触发 |
| `imagebrowser.h/.cpp` | 本地图像浏览：目录递归扫描（`scanSourceFrames` / `collectImageDirGroups`）、自然排序、异步缩略图、缩略图条 |
| `historypage.h/.cpp`、`historystore.h/.cpp` | 历史查询页面与 `res/history/history.json` 存储、CSV 导出（含缺陷明细） |
| `systemconfigdialog.h/.cpp` | 系统配置五页（系统 / 存图 / 日志 / 方案 / 通讯）读写 `SunSun.ini` |
| `dialogs.h/.cpp`、`dialogframe.h/.cpp` | 生产走势、关于、登录/切换用户、修改密码、用户配置、提示与确认弹窗 |
| `widgets.h/.cpp` | 自绘控件：相机页签、拼接画布、缺陷小图、胶囊滑动条、日志面板、生产走势图等 |
| `theme.h` | 全局样式表（深色主界面 / 浅色弹窗 / 控件样式） |
| `mvdalgoengine.h/.cpp` | **纯算子 SDK 引擎**：创建并驱动图像增强、图像滤波、图像二值化、矩形检测、DL 目标检测（GPU） |
| `detectioncontroller.h/.cpp` | 检测控制：分批、拼接、旋转、调用引擎、后处理、逐帧归属、OK/NG 判定、结果落盘、异步线程执行 |
| `defectpostprocess.h`、`defectnames.h` | 缺陷优先级、同位置去重、类别名归一 |
| `stitcher.h/.cpp` | 多帧纵向拼接 |
| `commchannel.h/.cpp` | TCP 通讯（服务端 / 客户端）、触发指令识别与回包 |
| `userstore.h/.cpp` | 用户账户与权限（ALL / Engineer / Operator） |
| `appconfig.h`、`appsettings.h`、`vmtypes.h` | 配置键封装、检测数据结构 |
| `ui_res/`、`uiassets.qrc`、`app.ico` | 界面切图与图标资源 |

## 算子流程（`mvdalgoengine.cpp::detect()`）

```
QImage（横向拼接大图，Gray8）
  └─ IMvdImage::InitImage(MONO8) + 逐行拷贝                    图像源（原图）
      ├─ IImageEnhanceTool    BrightAdjust / Gamma10 / Gain8 / Offset8 / Contrast100 / Sharpen3
      ├─ IImageFilterTool     高斯 / Kernel 3×3 / GaussKernelSize 9
      ├─ IImageBinaryTool     OTSU / Low 200 / High 255 / CompareType / NonROIPrcType 1
      ├─ IRectangleFindTool   EdgeType 8 / 极性 2-1-2-1 / EdgeStrength 5 / KernelSize 5 / Caliper 30
      └─ ICNNDetectTool       输入 = 图像源原图；SetROI = 矩形框（中心/宽高/角度）
                              MinScore 0.30 / MaxObjNum 1000 / MaxOverlap 0.50 / OrderType 3
```

- 前 4 步仅用于得到矩形框 ROI；DL 输出框坐标为原图像素坐标。
- 矩形结果仅在 `rectStatus != 0` 时有效；无有效矩形时 `SetROI(nullptr)` 回落整图并在日志给出提示。
- 模型文件通过 `LoadModelData(void*)` 加载（`QByteArray::data()` 非 const）；`applyModelPath()` 支持运行时切换。
- 视觉参数（系统配置 → 方案）：`edgeThreshold` → `EdgeStrength`；`filterSize` → 滤波 `KernelWidth/Height`；`thresholdMode` → 二值化 `BinaryType`；`polarity` → `CompareType`（由白到黑 = LessEq(1)，由黑到白 = GreaterEq(0)）；`lowThreshold` → `LowThreshold`。

## 检测与后处理（`detectioncontroller.cpp`）

1. **分批**：按 `detect/framesPerStitch`（默认 4）把帧列表分成若干片；不能整除时均衡分配（如 5 帧 → 3 + 2）；`stitchEnabled=false` 或仅 1 帧时按单片处理。
2. **拼接与旋转**：`stitchFrames()` 拼接并记录每帧的纵向区间（`FrameMeta`）；统一高度后左旋 90° 得到横向大图，送检、展示、小图、落盘、历史均使用该横向图。
3. **引擎调用**：`m_engine->detect(modelImage, &frame, &why)` 一次跑完整链；每片独立判断结果是否可信，失败时判 NG 并归档 `res/NG/检测异常/`。
4. **后处理**：`mergeDefectsByPriority()` 在引擎返回前按 破片 > 焊带缺失 > 焊带滑移 > 焊带偏移 合并重叠框（IoU ≥ 0.30 或包含 ≥ 0.60；同类保留高置信度）。
5. **逐帧归属**：`assignFrameInfo()` 将横向框逆变换回原始帧坐标，写入 `frameIndex / frameName / frameBox`。
6. **判定与落盘**：无缺陷框且结果可信 → OK，否则 NG；按 `res/OK/<名>_OK.bmp`、`res/NG/<类别>/<名>_<类别>.bmp` 保存原图，按配置保存渲染图、拼接图；`appendBatch()` 写入历史库。
7. **并发模型**：`runAsync()` 在线程池中执行，`runFinished` 排队回主线程刷新界面；在线/离线扫描、序列切换、停止检测、批量导入均围绕该模型实现。

## 关键配置（`bin/SunSun.ini`）

- `[detect] modelPath / minScore / framesPerStitch / stitchEnabled / rotate90 / rotateLeft`
- `[save] resRoot / okOrigin / okRender / ngOrigin / ngRender / originQuality / renderQuality / *Dir`
- `[online] captureDir`
- `[comm] mode / port / host / triggerCommand / localOnly`
- `[clean] enabled / okDays / ngDays / okRenderDays / ngRenderDays / diskFreeGb`
- `[log] info / error / debug / warn / dir / keepDays / diskFreeGb`
- `[vision] edgeThreshold / filterSize / thresholdMode / polarity / lowThreshold`
- `[users] accounts / current`，`[ui] title / startMaximized`，`[startup] autoStart`，`[paths] csvDir`

## 界面实现约定

- 纯代码布局（无 `.ui` 文件），样式集中在 `theme.h`；主界面与历史查询页共用相机页签、画布、缺陷小图等控件。
- 自绘控件：`CameraTabBar`（相机1/2 页签）、`CanvasWidget`（拼接大图缩放/平移/缺陷框叠加）、`DefectCellStrip`（缺陷小图）、`PillScrollBar`（胶囊滑动条）、`LightCombo`（下拉框）、`LogPanel`（日志栏）、`TrendChart`（生产走势）。
- 窗口无边框，最小化/最大化/关闭按钮与拖动、四边缩放由 `mainwindow.cpp` 处理。

## 数据与结果

- 结果图：`res/OK/<输入图像名>_OK.bmp`、`res/NG/<缺陷类别>/<输入图像名>_<缺陷类别>.bmp`、`res/NG/检测异常/…_检测异常.bmp`
- 内部结果：`res/拼接/<时间戳>_s<n>_stitched.jpg`、`res/OK|NG/渲染/*.jpg`
- 历史库：`res/history/history.json`（键：`seq / glassId / time / verdict / defectCount / elapsedMs / trigger / unreliable / issue / defects[]`；缺陷含 `name / camera / box / px / py / pw / ph / score / frame / frameName / fx / fy / fw / fh`）
- 日志：`res/log/sunSun_YYYYMMDD.log`

## 调试与自测入口

| 命令 | 用途 |
|---|---|
| `sunSun.exe --images=<目录> --detect --exit-after` | 预载本地图像并检测一次后退出 |
| `sunSun.exe --probe=<目录>` | 单相机定向检测，输出 `bin/probe.log` |
| `sunSun.exe --offline-probe=<目录>` | 离线模式整目录导入并检测，输出 `bin/offline_probe.log`（含 `import_ms`） |
| `sunSun.exe --shots=<目录> --exit-after` | 自动截取各界面 PNG 并输出 `_selftest.log` |

日志级别：`0` 信息、`1` 警告、`2` 错误。

## 扩展指引

- **更换模型**：将新的 `*_Nvidia.bin` 放入 `bin/data/1/`，在 `SunSun.ini` 的 `detect/modelPath` 指向该文件，或运行时在“系统配置 → 方案 → 模型文件”选择，点“确定”即时生效。
- **调整算子参数**：默认值位于 `MvdAlgoEngine::initialize()`；界面可调项映射见上文“视觉参数”。
- **新增缺陷类别**：在 `defectnames.h` 的归一表与统计列表中维护类名；在 `defectpostprocess.h` 中维护优先级。
- **修改界面样式**：切图资源置于 `ui_res/` 并登记 `uiassets.qrc`；颜色/尺寸集中在 `theme.h` 与 `widgets.cpp`。
