#include "mvdalgoengine.h"
#include "defectpostprocess.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <cstring>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

// 算子 SDK 头文件为 GBK 源码，工程用 /utf-8 编译时会产生 C4828 提示；这里只屏蔽提示不影响功能
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable : 4828 4005 4100 4244 4245 4819)
#endif
#include "MVDCore.h"
#include "MVD_ErrorDefine.h"
#include "MVDImageCpp.h"
#include "MVDShapeCpp.h"
#include "ImageFilterCpp.h"
#include "ImageBinaryCpp.h"
#include "ImageEnhanceCpp.h"
#include "RectangleFindCpp.h"
#include "CNNDetectCpp.h"
#if defined(_MSC_VER)
#  pragma warning(pop)
#endif

using namespace VisionDesigner;

// ---------------------------------------------------------------------------
// 内部实现：算子实例与当前生效参数
// ---------------------------------------------------------------------------
struct MvdAlgoEngine::Impl
{
    ImageFilter::IImageFilterTool     *filter  = nullptr;  // 图像滤波
    ImageBinary::IImageBinaryTool     *binary  = nullptr;  // 图像二值化
    ImageEnhance::IImageEnhanceTool   *enhance = nullptr;  // 图像增强
    RectangleFind::IRectangleFindTool *rect    = nullptr;  // 矩形检测
    CNNDetect::ICNNDetectTool         *cnn     = nullptr;  // DL目标检测

    QString modelPath;      // 已加载模型绝对路径
    double  minScore = 0.3; // 置信度阈值（与 detect/minScore 一致）
    VisionParams vision;    // 当前视觉参数（极性算子 SDK 不支持，仅记录）
    bool visionValid = false;
};

namespace {

QString exText(const char *stage, const IMVDException &ex)
{
    return QStringLiteral("%1 异常 0x%2：%3")
        .arg(QString::fromUtf8(stage))
        .arg(static_cast<quint32>(ex.GetErrorCode()), 8, 16, QLatin1Char('0'))
        .arg(QString::fromUtf8(ex.GetDescription() ? ex.GetDescription() : ""));
}

// 统一 SetRunParam：失败只返回 false 并给出原因，不抛出到上层
template <typename Tool>
bool setParam(Tool *tool, const char *key, const QByteArray &value, QString *err = nullptr)
{
    if (!tool)
        return false;
    try {
        tool->SetRunParam(key, value.constData());
        return true;
    } catch (IMVDException &ex) {
        if (err)
            *err = exText(key, ex);
        return false;
    } catch (...) {
        if (err)
            *err = QStringLiteral("%1 写入异常").arg(QString::fromUtf8(key));
        return false;
    }
}

template <typename Tool>
QString getParam(Tool *tool, const char *key)
{
    if (!tool)
        return QString();
    char buf[256] = {0};
    try {
        tool->GetRunParam(key, buf);
    } catch (...) {
        return QString();
    }
    return QString::fromUtf8(buf).trimmed();
}

// 阈值方式（0=固定 1=自动OTSU 2=相对均值）→ 算子 BinaryType 枚举值
QByteArray binaryTypeFor(int mode)
{
    switch (mode) {
    case 1:  return QByteArrayLiteral("4");   // OTSU 大津
    case 2:  return QByteArrayLiteral("2");   // 均值
    case 0:
    default: return QByteArrayLiteral("1");   // 硬阈值
    }
}

int modeFromBinaryType(const QString &value)
{
    if (value == QStringLiteral("4"))
        return 1;
    if (value == QStringLiteral("2"))
        return 2;
    return 0;
}

} // namespace

MvdAlgoEngine::MvdAlgoEngine(QObject *parent)
    : QObject(parent)
    , d(new Impl)
{
}

MvdAlgoEngine::~MvdAlgoEngine()
{
    shutdown();
    delete d;
    d = nullptr;
}

bool MvdAlgoEngine::initialize(QString *error)
{
    if (m_ready)
        return true;

    auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        emit logMessage(message, 2);
        return false;
    };

    try {
        int ret = CreateImageFilterToolInstance(&d->filter);
        if (ret != MVD_OK || !d->filter)
            return fail(QStringLiteral("创建图像滤波算子失败：0x%1")
                            .arg(static_cast<quint32>(ret), 8, 16, QLatin1Char('0')));

        ret = CreateImageBinaryToolInstance(&d->binary);
        if (ret != MVD_OK || !d->binary)
            return fail(QStringLiteral("创建图像二值化算子失败：0x%1")
                            .arg(static_cast<quint32>(ret), 8, 16, QLatin1Char('0')));

        ret = CreateImageEnhanceToolInstance(&d->enhance);
        if (ret != MVD_OK || !d->enhance)
            return fail(QStringLiteral("创建图像增强算子失败：0x%1")
                            .arg(static_cast<quint32>(ret), 8, 16, QLatin1Char('0')));

        ret = CreateRectangleFindToolInstance(&d->rect);
        if (ret != MVD_OK || !d->rect)
            return fail(QStringLiteral("创建矩形检测算子失败：0x%1")
                            .arg(static_cast<quint32>(ret), 8, 16, QLatin1Char('0')));

        ret = CreateCNNDetectToolInstance(&d->cnn, MVD_PLATFORM_GPU);
        if (ret != MVD_OK || !d->cnn)
            return fail(QStringLiteral("创建 DL 目标检测算子失败（GPU）：0x%1")
                            .arg(static_cast<quint32>(ret), 8, 16, QLatin1Char('0')));
    } catch (IMVDException &ex) {
        return fail(exText("算子创建", ex));
    } catch (...) {
        return fail(QStringLiteral("算子创建出现未知异常"));
    }

    // ---- 默认参数：与 001.sol 各模块实际值逐项一致（平台 SDK 回读 + 算子 SetRunParam 校验）----
    //      视觉参数 5 项仍由系统配置「方案」页覆盖（边缘阈值/滤波尺寸/阈值方式/极性/低阈值）。
    VisionParams def;
    def.edgeThreshold = 5;
    def.filterSize = 3;
    def.thresholdMode = 1;   // 自动（OTSU）
    def.polarity = 1;        // 由黑到白（v1 口径：CompareType != LessEq）
    def.lowThreshold = 200;

    // 图像滤波1：高斯 FilterType=1 / KernelWidth=KernelHeight=3 / GaussKernelSize=9 / Edge*阈值=0(默认)
    setParam(d->filter, "FilterType", QByteArrayLiteral("1"));
    setParam(d->filter, "KernelWidth", QByteArray::number(def.filterSize));
    setParam(d->filter, "KernelHeight", QByteArray::number(def.filterSize));
    // sol 中 GaussKernelSize=9（v1「滤波尺寸」只写 KernelWidth/KernelHeight，不改高斯核）
    setParam(d->filter, "GaussKernelSize", QByteArrayLiteral("9"));

    // 图像二值化1：OTSU(4) / Low=200 / High=255 / Kernel 3·3·3 / CompareType=3 / ThresholdOffset=0 / NonROI=1
    setParam(d->binary, "BinaryType", binaryTypeFor(def.thresholdMode));
    setParam(d->binary, "LowThreshold", QByteArray::number(def.lowThreshold));
    setParam(d->binary, "HighThreshold", QByteArrayLiteral("255"));
    // sol 原值 CompareType=3(NotEqual)；v1 读取口径把它归为极性=由黑到白(1)；
    // 之后一旦保存视觉参数，按 v1 applyVisionParams 口径写 LessEq(1)/GreaterEq(0)
    setParam(d->binary, "CompareType", QByteArrayLiteral("3"));
    setParam(d->binary, "NonROIPrcType", QByteArrayLiteral("1"));

    // 图像增强1：BrightAdjust(4) / SharpenKernelSize=3 / ContrastFactor=100 / GammaVal=10 / BrightGain=8 / BrightOffset=8
    setParam(d->enhance, "EnhanceType", QByteArrayLiteral("4"));
    setParam(d->enhance, "SharpenKernelSize", QByteArrayLiteral("3"));
    setParam(d->enhance, "ContrastFactor", QByteArrayLiteral("100"));
    setParam(d->enhance, "GammaVal", QByteArrayLiteral("10.0"));
    setParam(d->enhance, "BrightGain", QByteArrayLiteral("8"));
    setParam(d->enhance, "BrightOffset", QByteArrayLiteral("8"));

    // 矩形检测1：EdgeType=8(Farthest) / 极性 上2 下1 左2 右1 / EdgeStrength=5 / KernelSize=5 / CaliperNum=30
    //           IdeaWidth/Height=10 / ProjectLen=5 / RejectNum=0 / RejectDist=5 / FitInitType=2(LLS) / FitFun=2(Huber)
    setParam(d->rect, "EdgeType", QByteArrayLiteral("8"));
    setParam(d->rect, "EdgeUpPolarity", QByteArrayLiteral("2"));
    setParam(d->rect, "EdgeDownPolarity", QByteArrayLiteral("1"));
    setParam(d->rect, "EdgeLeftPolarity", QByteArrayLiteral("2"));
    setParam(d->rect, "EdgeRightPolarity", QByteArrayLiteral("1"));
    setParam(d->rect, "EdgeStrength", QByteArray::number(def.edgeThreshold));
    setParam(d->rect, "KernelSize", QByteArrayLiteral("5"));
    setParam(d->rect, "CaliperNum", QByteArrayLiteral("30"));
    setParam(d->rect, "IdeaWidth", QByteArrayLiteral("10"));
    setParam(d->rect, "IdeaHeight", QByteArrayLiteral("10"));
    setParam(d->rect, "ProjectLen", QByteArrayLiteral("5"));
    setParam(d->rect, "RejectNum", QByteArrayLiteral("0"));
    setParam(d->rect, "RejectDist", QByteArrayLiteral("5"));
    setParam(d->rect, "FitInitType", QByteArrayLiteral("2"));
    setParam(d->rect, "FitFun", QByteArrayLiteral("2"));

    // DL目标检测G1：MaxObjNum=1000（算子默认 1 必须放开）/ MinScore=0.3 / OrderType=3(Score)
    // MaxOverlap（最大重叠率/NMS IoU）：按《最终模型 V6 说明》部署参数 NMS IoU 0.50 设置
    // （001.sol 旧 V4 方案为 0.3；最终 V6 模型交付说明明确 conf 0.30、NMS IoU 0.50）
    setParam(d->cnn, "MaxObjNum", QByteArrayLiteral("1000"));
    setParam(d->cnn, "MinScore", QByteArray::number(d->minScore, 'f', 3));
    setParam(d->cnn, "MaxOverlap", QByteArrayLiteral("0.5"));
    setParam(d->cnn, "OrderType", QByteArrayLiteral("3"));

    d->vision = def;
    d->visionValid = true;
    m_ready = true;
    emit logMessage(QStringLiteral("纯算子 SDK 引擎就绪：图像增强 → 图像滤波 → 图像二值化 → 矩形检测(得ROI) → DL目标检测"
                                   "（GPU，DL 输入=原图、ROI=矩形框，参数与 001.sol 对齐，不使用 .sol 方案文件）"),
                    0);
    return true;
}

void MvdAlgoEngine::shutdown()
{
    if (!d)
        return;
    try {
        if (d->cnn) {
            DestroyCNNDetectToolInstance(d->cnn);
            d->cnn = nullptr;
        }
        if (d->rect) {
            DestroyRectangleFindToolInstance(d->rect);
            d->rect = nullptr;
        }
        if (d->enhance) {
            DestroyImageEnhanceToolInstance(d->enhance);
            d->enhance = nullptr;
        }
        if (d->binary) {
            DestroyImageBinaryToolInstance(d->binary);
            d->binary = nullptr;
        }
        if (d->filter) {
            DestroyImageFilterToolInstance(d->filter);
            d->filter = nullptr;
        }
    } catch (...) {
        // 退出阶段忽略异常，避免拖垮收尾
    }
    m_ready = false;
}

bool MvdAlgoEngine::isLoaded() const
{
    // 模型已成功加载且引擎就绪才算可检测
    return m_ready && !d->modelPath.isEmpty();
}

QStringList MvdAlgoEngine::moduleSummary() const
{
    QStringList list;
    list << QStringLiteral("图像源（内存直送） [ImageSource]")
         << QStringLiteral("图像增强1 [ImageEnhance]")
         << QStringLiteral("图像滤波1 [ImageFilter]")
         << QStringLiteral("图像二值化1 [ImageBinary]")
         << QStringLiteral("矩形检测1 [RectangleFind] (输出矩形 ROI)")
         << QStringLiteral("DL目标检测G1 [CNNDetect] (原图 + 矩形 ROI)");
    return list;
}

QString MvdAlgoEngine::detectModelPath() const
{
    return d ? d->modelPath : QString();
}

bool MvdAlgoEngine::setDetectModelPath(const QString &path, QString *error)
{
    auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        emit logMessage(message, 2);
        return false;
    };

    if (!m_ready || !d->cnn)
        return fail(QStringLiteral("模型加载失败：算子引擎未初始化"));

    const QFileInfo fi(path);
    QFile file(fi.absoluteFilePath());
    if (!file.exists())
        return fail(QStringLiteral("模型文件不存在：%1").arg(path));
    if (!file.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("模型文件无法打开：%1").arg(path));

    QByteArray bytes = file.readAll();
    file.close();
    if (bytes.isEmpty())
        return fail(QStringLiteral("模型文件为空：%1").arg(path));

    try {
        // 与示例一致：直接把 .bin 字节交给 DL 目标检测算子（GPU 模型）
        d->cnn->GetBasicParam()->LoadModelData(bytes.data(),
                                               static_cast<unsigned int>(bytes.size()));
    } catch (IMVDException &ex) {
        return fail(QStringLiteral("模型加载异常：%1").arg(exText("LoadModelData", ex)));
    } catch (...) {
        return fail(QStringLiteral("模型加载出现未知异常"));
    }

    d->modelPath = fi.absoluteFilePath();
    emit logMessage(QStringLiteral("DL 模型已加载：%1（%2 MB）")
                        .arg(fi.fileName())
                        .arg(bytes.size() / (1024.0 * 1024.0), 0, 'f', 1),
                    0);
    return true;
}

double MvdAlgoEngine::detectMinScore() const
{
    return d ? d->minScore : 0.3;
}

bool MvdAlgoEngine::setDetectMinScore(double score, QString *error)
{
    if (!m_ready || !d->cnn) {
        if (error)
            *error = QStringLiteral("算子引擎未初始化");
        return false;
    }
    const double v = qBound(0.01, score, 1.0);
    QString why;
    if (!setParam(d->cnn, "MinScore", QByteArray::number(v, 'f', 3), &why)) {
        if (error)
            *error = why;
        emit logMessage(QStringLiteral("设置置信度阈值失败：%1").arg(why), 1);
        return false;
    }
    d->minScore = v;
    return true;
}

bool MvdAlgoEngine::applyVisionParams(const VisionParams &params, QStringList *applied,
                                      QStringList *missing)
{
    QStringList ok;
    QStringList fail;
    if (!m_ready) {
        if (applied)
            applied->clear();
        if (missing) {
            missing->clear();
            *missing << QStringLiteral("算子引擎未初始化");
        }
        return false;
    }

    // 逐项写入并回读确认
    auto applyOne = [&](const QString &label, auto *tool, const char *key, const QByteArray &val) {
        QString why;
        if (!setParam(tool, key, val, &why)) {
            fail << QStringLiteral("%1（%2）").arg(label, why);
            return;
        }
        const QString back = getParam(tool, key);
        if (!back.isEmpty() && back != QString::fromLatin1(val)) {
            fail << QStringLiteral("%1（回读 %2 ≠ 写入 %3）").arg(label, back, QString::fromLatin1(val));
            return;
        }
        ok << label;
    };

    applyOne(QStringLiteral("边缘阈值(矩形检测)"), d->rect, "EdgeStrength",
             QByteArray::number(qBound(0, params.edgeThreshold, 255)));
    const QByteArray k = QByteArray::number(qMax(1, params.filterSize));
    applyOne(QStringLiteral("滤波尺寸(图像滤波)"), d->filter, "KernelWidth", k);
    applyOne(QStringLiteral("滤波尺寸(图像滤波)"), d->filter, "KernelHeight", k);
    applyOne(QStringLiteral("阈值方式(图像二值化)"), d->binary, "BinaryType",
             binaryTypeFor(params.thresholdMode));
    applyOne(QStringLiteral("低阈值(图像二值化)"), d->binary, "LowThreshold",
             QByteArray::number(qBound(0, params.lowThreshold, 255)));
    // 极性：与 v1 平台模块口径一致 —— 由白到黑(0)=LessEq(1)，由黑到白(1)=GreaterEq(0)。
    // 算子二进制比较类型枚举：0=GreaterEq / 1=LessEq / 2=Equal / 3=NotEqual。
    applyOne(QStringLiteral("极性(图像二值化)"), d->binary, "CompareType",
             params.polarity == 0 ? QByteArrayLiteral("1") : QByteArrayLiteral("0"));

    d->vision = params;
    d->visionValid = true;
    if (applied)
        *applied = ok;
    if (missing)
        *missing = fail;
    return !ok.isEmpty();
}

bool MvdAlgoEngine::readVisionParams(VisionParams *out, QStringList *missing) const
{
    if (!m_ready) {
        if (missing)
            *missing << QStringLiteral("算子引擎未初始化");
        return false;
    }
    if (!out)
        return false;

    VisionParams p = d->vision;

    const QString edge = getParam(d->rect, "EdgeStrength");
    if (!edge.isEmpty())
        p.edgeThreshold = edge.toInt();

    const QString kw = getParam(d->filter, "KernelWidth");
    if (!kw.isEmpty())
        p.filterSize = kw.toInt();

    const QString bt = getParam(d->binary, "BinaryType");
    if (!bt.isEmpty())
        p.thresholdMode = modeFromBinaryType(bt);

    const QString low = getParam(d->binary, "LowThreshold");
    if (!low.isEmpty())
        p.lowThreshold = low.toInt();

    // 极性：与 v1 读取口径一致（CompareType==LessEq(1) → 由白到黑(0)，其它 → 由黑到白(1)）
    const QString ct = getParam(d->binary, "CompareType");
    if (!ct.isEmpty())
        p.polarity = (ct == QStringLiteral("1")) ? 0 : 1;
    else if (!d->visionValid)
        p.polarity = 1;

    *out = p;
    if (missing)
        missing->clear();
    return true;
}

bool MvdAlgoEngine::detect(const QImage &image, FrameResult *out, QString *error)
{
    if (!out)
        return false;
    *out = FrameResult();

    auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        out->error = message;
        out->moduleErrors << message;
        emit logMessage(QStringLiteral("检测执行失败：%1").arg(message), 2);
        return false;
    };

    if (!m_ready || !d->cnn)
        return fail(QStringLiteral("算子引擎未初始化"));
    if (d->modelPath.isEmpty())
        return fail(QStringLiteral("DL 模型尚未加载"));
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return fail(QStringLiteral("输入图像为空"));

    QElapsedTimer total;
    total.start();

    // 统一转 8 位灰度（与模型训练输入一致）
    const QImage gray = (image.format() == QImage::Format_Grayscale8)
                            ? image
                            : image.convertToFormat(QImage::Format_Grayscale8);

    // 1) 图像源：内存直送 IMvdImage（不需要落盘临时 BMP）
    IMvdImage *src = nullptr;
    if (CreateImageInstance(&src) != MVD_OK || !src)
        return fail(QStringLiteral("创建 SDK 图像实例失败"));
    try {
        src->InitImage(static_cast<unsigned int>(gray.width()),
                       static_cast<unsigned int>(gray.height()), MVD_PIXEL_MONO_08);
        MVD_DATA_CHANNEL_INFO *ch = src->GetImageData(0);
        if (!ch || !ch->pData)
            throw IMVDException(MVD_MODUL_IMAGE, MVD_E_RESOURCE);
        // nRowStep 是 SDK 内部每行字节数（可能对齐），按它拷贝避免行错位
        const int rowStep = (ch->nRowStep >= static_cast<unsigned int>(gray.width()))
                                ? static_cast<int>(ch->nRowStep)
                                : gray.width();
        for (int y = 0; y < gray.height(); ++y) {
            std::memcpy(ch->pData + static_cast<size_t>(y) * rowStep,
                        gray.constScanLine(y), static_cast<size_t>(gray.width()));
        }
    } catch (IMVDException &ex) {
        DestroyImageInstance(src);
        return fail(QStringLiteral("送图失败：%1").arg(exText("InitImage", ex)));
    } catch (...) {
        DestroyImageInstance(src);
        return fail(QStringLiteral("送图出现未知异常"));
    }

    // 2) 图像增强 → 图像滤波 → 图像二值化 → 矩形检测：严格按 001.sol 实际连线执行
    //    （VmServer.xml：图像源1(2)→图像增强1(5)→图像滤波1(0)→图像二值化1(4)→矩形检测1(6)）。
    //    前 4 步只为得到矩形框及位置（ROI），最终 DL 检测范围 = 原图中该矩形框区域。
    IMvdImage *cur = src;

    auto runStage = [&](const QString &stageName, auto *tool, IMvdImage *input) -> IMvdImage * {
        if (!tool)
            return nullptr;
        QElapsedTimer t;
        t.start();
        try {
            tool->SetInputImage(input);
            tool->Run();
            IMvdImage *o = tool->GetResult() ? tool->GetResult()->GetOutputImage() : nullptr;
            out->outputs.append(qMakePair(QStringLiteral("%1耗时(ms)").arg(stageName),
                                          QString::number(t.nsecsElapsed() / 1e6, 'f', 1)));
            return o;
        } catch (IMVDException &ex) {
            out->outputs.append(qMakePair(QStringLiteral("%1异常").arg(stageName),
                                          exText(stageName.toUtf8().constData(), ex)));
            return nullptr;
        } catch (...) {
            out->outputs.append(qMakePair(QStringLiteral("%1异常").arg(stageName),
                                          QStringLiteral("未知异常")));
            return nullptr;
        }
    };

    if (IMvdImage *eo = runStage(QStringLiteral("图像增强"), d->enhance, cur))
        cur = eo;
    if (IMvdImage *fo = runStage(QStringLiteral("图像滤波"), d->filter, cur))
        cur = fo;
    if (IMvdImage *bo = runStage(QStringLiteral("图像二值化"), d->binary, cur))
        cur = bo;

    // 矩形检测：采集矩形结果（对应方案 矩形检测1 输出）
    if (d->rect) {
        QElapsedTimer t;
        t.start();
        try {
            d->rect->SetInputImage(cur);
            d->rect->Run();
            RectangleFind::IRectangleFindResult *rr = d->rect->GetResult();
            out->rectStatus = rr ? rr->GetStatus() : -1;
            IMvdRectangleF *rb = rr ? rr->GetRectangleBox() : nullptr;
            // RectangleFind 状态：0=查找失败，1=查找成功；仅成功时矩形框数据有效
            if (rb && out->rectStatus != 0) {
                out->hasRect = true;
                out->rect.centerX = rb->GetCenterX();
                out->rect.centerY = rb->GetCenterY();
                out->rect.width = rb->GetWidth();
                out->rect.height = rb->GetHeight();
                out->rect.angle = rb->GetAngle();
            }
            out->outputs.append(qMakePair(QStringLiteral("矩形检测耗时(ms)"),
                                          QString::number(t.nsecsElapsed() / 1e6, 'f', 1)));
        } catch (IMVDException &ex) {
            out->rectStatus = -1;
            out->outputs.append(qMakePair(QStringLiteral("矩形检测异常"),
                                          exText("矩形检测", ex)));
        } catch (...) {
            out->rectStatus = -1;
            out->outputs.append(qMakePair(QStringLiteral("矩形检测异常"), QStringLiteral("未知异常")));
        }
    }

    // 3) DL 目标检测：输入图像 = 图像源1 原图（CheckedImages=图像源1.OutputImage）；
    //    检测范围（ROI）= 矩形检测1 结果框（001.sol：1.roicenterx/y/roiwidth/roiheight/roiangle←6.Rect*）。
    //    矩形检测未成功（status=0）时 ROI 置空按整图检测并记日志提示，避免整片无结果。
    QElapsedTimer dlTimer;
    dlTimer.start();
    bool ok = false;
    IMvdRectangleF *roiShape = nullptr;
    auto releaseRoi = [&roiShape]() {
        if (roiShape) {
            try {
                DestroyRectangleInstance(roiShape);
            } catch (...) {
            }
            roiShape = nullptr;
        }
    };
    try {
        d->cnn->SetInputImage(src);
        if (out->hasRect && out->rectStatus != 0) {
            const int cret = CreateRectangleInstance(
                &roiShape,
                static_cast<float>(out->rect.centerX),
                static_cast<float>(out->rect.centerY),
                static_cast<float>(out->rect.width),
                static_cast<float>(out->rect.height));
            if (cret != MVD_OK || !roiShape)
                throw IMVDException(MVD_MODUL_APP, cret);
            roiShape->SetAngle(static_cast<float>(out->rect.angle));
            d->cnn->SetROI(static_cast<IMvdShape *>(roiShape));   // 仅检测矩形框内区域
            out->outputs.append(qMakePair(
                QStringLiteral("DL ROI"),
                QStringLiteral("矩形框(%.1f,%.1f %.1fx%.1f)")
                    .arg(out->rect.centerX).arg(out->rect.centerY)
                    .arg(out->rect.width).arg(out->rect.height)));
            // 日志明确记录 DL 实际检测范围（矩形框 ROI），便于现场核对效果
            emit logMessage(QStringLiteral("DL 目标检测 ROI = 矩形框：中心(%1,%2) 尺寸 %3×%4 角度 %5°（原图坐标系）")
                                .arg(out->rect.centerX, 0, 'f', 1)
                                .arg(out->rect.centerY, 0, 'f', 1)
                                .arg(out->rect.width, 0, 'f', 1)
                                .arg(out->rect.height, 0, 'f', 1)
                                .arg(out->rect.angle, 0, 'f', 2),
                            0);
        } else {
            d->cnn->SetROI(nullptr);   // 停止/未检出矩形：整图
            out->outputs.append(qMakePair(QStringLiteral("DL ROI"),
                                          QStringLiteral("整图(未检出矩形)")));
            emit logMessage(QStringLiteral("矩形检测未得到有效矩形框（status=%1），本片 DL 按整图 ROI 检测")
                                .arg(out->rectStatus), 1);
        }
        d->cnn->Run();

        CNNDetect::ICNNDetectResult *res = d->cnn->GetResult();
        if (!res)
            throw IMVDException(MVD_MODUL_APP, MVD_E_NODATA);

        const int n = res->GetPredictNumber();
        for (int i = 0; i < n; ++i) {
            CNNDetect::ICNNDetectPredInfo *pi = res->GetPredictInfo(i);
            if (!pi)
                continue;
            DetectionBox db;
            db.label = pi->GetLabel();
            char name[128] = {0};
            pi->GetLabelName(name);
            QString labelName = QString::fromUtf8(name).trimmed();
            if (labelName.startsWith(QChar(0xFEFF)))   // 去掉 BOM
                labelName.remove(0, 1);
            db.labelName = labelName;
            db.confidence = pi->GetConfidence();
            if (IMvdRectangleF *b = pi->GetPredictBox()) {
                db.box.centerX = b->GetCenterX();
                db.box.centerY = b->GetCenterY();
                db.box.width = b->GetWidth();
                db.box.height = b->GetHeight();
                db.box.angle = b->GetAngle();
            }
            out->detections.append(db);
        }
        // T1：同一位置同时检出多种缺陷时，按 破片>焊带缺失>焊带滑移>焊带偏移 仅保留最高；
        //     同类别的重叠重复框同样合并（保留置信度更高者）。
        if (!out->detections.isEmpty()) {
            const int rawCount = out->detections.size();
            out->detections = mergeDefectsByPriority(out->detections);
            if (out->detections.size() < rawCount) {
                emit logMessage(QStringLiteral("同位置缺陷去重：%1 → %2 个缺陷框（优先级 破片>焊带缺失>焊带滑移>焊带偏移）")
                                    .arg(rawCount).arg(out->detections.size()), 0);
            }
            out->outputs.append(qMakePair(QStringLiteral("缺陷框数(去重)"),
                                          QStringLiteral("%1→%2").arg(rawCount).arg(out->detections.size())));
        }

        out->hasDetect = true;
        out->detectStatus = 0;
        out->executed = true;
        out->outputs.append(qMakePair(QStringLiteral("DL目标检测耗时(ms)"),
                                      QString::number(dlTimer.nsecsElapsed() / 1e6, 'f', 1)));
        ok = true;
        releaseRoi();
    } catch (IMVDException &ex) {
        releaseRoi();
        out->hasDetect = false;
        out->detectStatus = -1;
        const QString msg = exText("DL目标检测", ex);
        out->moduleErrors << msg;
        out->error = msg;
        if (error)
            *error = msg;
    } catch (...) {
        releaseRoi();
        out->hasDetect = false;
        out->detectStatus = -1;
        const QString msg = QStringLiteral("DL目标检测出现未知异常");
        out->moduleErrors << msg;
        out->error = msg;
        if (error)
            *error = msg;
    }

    out->elapsedMs = total.nsecsElapsed() / 1e6;

    if (src)
        DestroyImageInstance(src);

    if (!ok)
        emit logMessage(QStringLiteral("检测失败：%1").arg(out->error), 2);
    return ok;
}
