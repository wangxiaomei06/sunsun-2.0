#ifndef MVDALGOENGINE_H
#define MVDALGOENGINE_H

#include <QObject>
#include <QString>
#include <QStringList>

#include "vmtypes.h"

/**
 * @brief 纯算子 SDK 检测引擎（2.0，不使用 .sol 方案文件）
 *
 * 用 VisionMaster 算子 SDK（MVDAlgorithmSDK，C++ 接口）在代码内直接创建并驱动算子：
 *   图像源（内存直送 IMvdImage）
 *     → 图像增强   ImageEnhanceTool    （BrightAdjust / Gamma / 对比度 / 亮度增益偏移）  [sol 第1步]
 *     → 图像滤波   ImageFilterTool     （高斯；核尺寸 3/3，GaussKernelSize 9）            [sol 第2步]
 *     → 图像二值化 ImageBinaryTool     （OTSU / 低阈值 / 极性 CompareType / 非 ROI 保留原图）[sol 第3步]
 *     → 矩形检测   RectangleFindTool   （边缘阈值 / 边缘类型 / 极性 / 核 / 拟合参数）     [sol 第4步，得 ROI]
 *     → DL目标检测 CNNDetectTool       （V4 模型；输入=图像源原图，ROI=矩形检测1 结果框）
 * 各算子参数默认值与 001.sol 模块实际值逐项一致（2026-12-27 平台 SDK 回读核对）；
 * 但不再加载方案文件，也不依赖任何 .sol。
 *
 * 约定：
 *  1. 所有 SDK 调用都收敛在本类内，且只在所属线程（检测线程）调用；
 *  2. 模型文件只支持算子 SDK 的 .bin（随包 _Nvidia.bin，GPU 平台）；
 *  3. DL 检测始终用原始拼接图（与方案里「DL目标检测G1 CheckedImages=图像源1.OutputImage」一致），
 *     前三个算子只做流程完整性与参数配置，不改变送 DL 的图像。
 */
class MvdAlgoEngine : public QObject
{
    Q_OBJECT

public:
    explicit MvdAlgoEngine(QObject *parent = nullptr);
    ~MvdAlgoEngine() override;

    /** 创建算子实例并写入默认参数（此阶段还不加载模型） */
    bool initialize(QString *error = nullptr);
    /** 销毁算子实例（退出/收尾） */
    void shutdown();
    bool isLoaded() const;

    /** 引擎内算子清单（诊断/界面状态用） */
    QStringList moduleSummary() const;

    /** DL 模型路径（.bin，绝对路径）与加载 */
    QString detectModelPath() const;
    bool setDetectModelPath(const QString &path, QString *error = nullptr);

    /** 缺陷置信度阈值（MinScore） */
    double detectMinScore() const;
    bool setDetectMinScore(double score, QString *error = nullptr);

    /**
     * 系统配置「方案」页视觉参数（对应滤波/二值化/矩形检测三个算子）：
     *   apply：把界面值写入算子；read：从算子读回当前值。
     * missing 返回未能写入/读取的项（如算子 SDK 二值化没有极性参数）。
     */
    bool readVisionParams(VisionParams *out, QStringList *missing = nullptr) const;
    bool applyVisionParams(const VisionParams &params, QStringList *applied = nullptr,
                           QStringList *missing = nullptr);

    /**
     * 执行一次纯 SDK 检测流程（单张拼接图）。
     * 成功时 out->hasDetect=true 并填充 detections/rect/耗时等；DL 阶段异常返回 false。
     */
    bool detect(const QImage &image, FrameResult *out, QString *error = nullptr);

signals:
    void logMessage(const QString &text, int level);   // 0=信息 1=警告 2=错误

private:
    struct Impl;
    Impl *d = nullptr;
    bool m_ready = false;
};

#endif // MVDALGOENGINE_H
