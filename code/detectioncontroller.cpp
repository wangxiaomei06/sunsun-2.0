#include "detectioncontroller.h"
#include "appsettings.h"
#include "defectnames.h"
#include "defectpostprocess.h"
#include "mvdalgoengine.h"
#include "stitcher.h"

#include <QCoreApplication>
#include <QDir>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QPainter>
#include "appconfig.h"
#include <QStringList>
#include <QTransform>
#include <QThread>
#include <QVector>

#include <atomic>

#ifdef Q_OS_WIN
#include <objbase.h>
#endif

// 上屏不再预降采样：CanvasWidget 自己按缩放取样（缩小走缓存的逐级降采样，
// 放大只取可见区域），因此这里不保留「上屏最大宽度」常量。

// 绿色部署：相对路径一律基于 exe 所在目录解析
static QString resolveAgainstAppDir(const QString &path){
    if (path.isEmpty())
        return path;
    const QFileInfo fi(path);
    if (fi.isAbsolute())
        return path;
    return QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/") + path);
}

// 渲染图：把缺陷框与类别标到拼接图副本上（系统配置「存图」页的渲染图开关用）
static QImage renderPiece(const QImage &src, const QVector<DetectionBox> &defects, int seq){
    if (src.isNull())
        return QImage();
    QImage img = src.convertToFormat(QImage::Format_RGB32);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);

    const int h = img.height();
    const int penW = qMax(3, h / 400);
    const int fontPx = qMax(20, h / 55);
    QFont font = p.font();
    font.setPixelSize(fontPx);
    font.setBold(true);
    p.setFont(font);

    p.setPen(QPen(QColor("#F76900"), penW));
    p.setBrush(Qt::NoBrush);
    for (const DetectionBox &d : defects) {
        const QRectF r(d.box.centerX - d.box.width / 2.0,
                       d.box.centerY - d.box.height / 2.0,
                       d.box.width, d.box.height);
        p.drawRect(r);

        const QString label = QStringLiteral("%1 %2%")
                                  .arg(canonicalDefectName(d.labelName))
                                  .arg(d.confidence * 100.0, 0, 'f', 1);
        const QFontMetricsF fm(font);
        const QRectF textRect = fm.boundingRect(label).adjusted(-penW * 2, -penW, penW * 2, penW);
        QRectF boxRect(r.left(), r.top() - textRect.height(), textRect.width(), textRect.height());
        if (boxRect.top() < 0)
            boxRect.moveTop(r.top());
        p.fillRect(boxRect, QColor(0xF7, 0x69, 0x00, 210));
        p.setPen(QColor("#FFFFFF"));
        p.drawText(boxRect, Qt::AlignCenter, label);
        p.setPen(QPen(QColor("#F76900"), penW));
    }

    // 左上角标注序列号，便于对着历史列表核对
    const QString cap = QStringLiteral("序列 %1").arg(seq);
    const QFontMetricsF fm(font);
    const QRectF capRect(penW * 4, penW * 4,
                         fm.horizontalAdvance(cap) + penW * 6, fm.height() + penW * 2);
    p.fillRect(capRect, QColor(0, 0, 0, 160));
    p.setPen(QColor("#FFFFFF"));
    p.drawText(capRect, Qt::AlignCenter, cap);
    p.end();
    return img;
}

DetectionController::DetectionController(QObject *parent)
    : QObject(parent)
{
    // runFinished 跨线程排队投递需要注册元类型
    qRegisterMetaType<DetectionController::RunResult>("DetectionController::RunResult");
    m_resRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/res");
}

DetectionController::~DetectionController()
{
    // SDK 对象只能在它自己的线程里销毁：线程还在时先转发过去收尾，
    // 线程已结束时直接本地收尾（此时不会有两个线程同时碰 SDK）
    QThread *t = thread();
    if (t && t != QThread::currentThread() && t->isRunning()) {
        QMetaObject::invokeMethod(this, [this]() { shutdownInWorker(); },
                                  Qt::BlockingQueuedConnection);
        return;
    }
    shutdownInWorker();
}

// ---------------------------------------------------------------------------
// 线程归属
// 所有 VM SDK 调用都必须在控制器所属线程（检测线程）里执行。主线程调用公开接口时
// 由下面的转发层排队到检测线程执行，避免两个线程同时操作同一套 SDK 模块。
// ---------------------------------------------------------------------------
bool DetectionController::inWorker() const
{
    QThread *t = thread();
    // 还没被 moveToThread / 线程未运行时，直接在当前线程执行（不可阻塞等待，
    // 否则调用方会死等一个永远不会处理事件的目标线程）
    return !t || t == QThread::currentThread() || !t->isRunning();
}

void DetectionController::cacheReady(bool ready)
{
    QMutexLocker locker(&m_metaMutex);
    m_readyCache = ready;
}

void DetectionController::cacheModelPath(const QString &path)
{
    QMutexLocker locker(&m_metaMutex);
    m_modelPathCache = path;
}

bool DetectionController::initialize(QString *error)
{
    if (!inWorker()) {
        bool ok = false;
        QString err;
        QMetaObject::invokeMethod(
            this, [this, &ok, &err]() { ok = initializeImpl(&err); },
            Qt::BlockingQueuedConnection);
        if (error) *error = err;
        return ok;
    }
    return initializeImpl(error);
}

bool DetectionController::initializeImpl(QString *error)
{
    if (m_initialized)
        return true;

#ifdef Q_OS_WIN
    // VM SDK 的模块内部用到 COM。主线程在 QApplication 构造时已由 OleInitialize 初始化为
    // STA，检测线程是新线程，必须自己初始化——否则 SDK 在后台线程里的 COM 调用会抛异常
    // （表现为每次检测都生成一份 bin/sunSun.exe-*.dmp 崩溃记录，功能看起来却正常）。
    if (!m_comInitialized) {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        m_comInitialized = (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE);
        if (!m_comInitialized)
            emit logMessage(QStringLiteral("检测线程 COM 初始化失败（0x%1），后台检测可能异常")
                                .arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0')), 1);
    }
#endif

    // 结果根目录要在 SDK 起来之前就定好：SDK 初始化本身会打一条日志，
    // 那时如果还用构造函数里的 exe/res 默认值，就会凭空建出 bin/res/log
    QSettings *settings = appSettings();
    m_resRoot = resolveAgainstAppDir(
        settings->value(QStringLiteral("save/resRoot"), m_resRoot).toString());
    m_engine = new MvdAlgoEngine(this);
    connect(m_engine, &MvdAlgoEngine::logMessage,
            this, &DetectionController::logMessage);
    if (!m_engine->initialize(error))
        return false;
    m_initialized = true;

    m_minScore = settings->value(QStringLiteral("detect/minScore"), 0.3).toDouble();
    m_stitchEnabled = settings->value(QStringLiteral("detect/stitchEnabled"), true).toBool();
    m_uniformHeight = settings->value(QStringLiteral("detect/uniformHeight"), 0).toInt();
    m_dropBlank = settings->value(QStringLiteral("detect/dropBlank"), false).toBool();
    m_rotate90 = settings->value(QStringLiteral("detect/rotate90"), true).toBool();
    // 旋转方向：left（默认，逆时针 90°）= 拼接长条的顶端转到左侧
    m_rotateLeft = settings->value(QStringLiteral("detect/rotateLeft"), true).toBool();
    m_framesPerStitch = qMax(1, settings->value(QStringLiteral("detect/framesPerStitch"), 4).toInt());
    return true;
}

bool DetectionController::loadSolution(const QString &path, QString *error)
{
    // 2.0：纯算子 SDK，不再读取 .sol 方案文件；保留该函数名以兼容主窗口调用，
    // path 参数忽略，仅用于「初始化引擎并加载模型」。
    Q_UNUSED(path)
    if (!inWorker()) {
        bool ok = false;
        QString err;
        QMetaObject::invokeMethod(
            this, [this, &ok, &err]() { ok = loadSolutionImpl(QString(), &err); },
            Qt::BlockingQueuedConnection);
        if (error) *error = err;
        return ok;
    }
    return loadSolutionImpl(QString(), error);
}

bool DetectionController::loadSolutionImpl(const QString &path, QString *error)
{
    Q_UNUSED(path)

    if (!initializeImpl(error))
        return false;

    // 模型加载（不使用 .sol）：优先 detect/modelPath（相对 exe 目录解析），
    // 留空或文件不存在时回落 data/1 随包模型：
    //   1) 暂定最终模型 Detect_1_2_202612271444533_V6_Nvidia.bin
    //   2) data/1 下任意 *_Nvidia.bin（按文件名排序取首个；更换暂定模型时无需改代码）
    QSettings *settings = appSettings();
    const QString configured = resolveAgainstAppDir(
        settings->value(QStringLiteral("detect/modelPath")).toString());
    QString modelPath;
    if (!configured.isEmpty() && QFile::exists(configured)) {
        modelPath = configured;
    } else {
        const QDir modelDir(QCoreApplication::applicationDirPath() + QStringLiteral("/data/1"));
        const QString v6 = modelDir.absoluteFilePath(
            QStringLiteral("Detect_1_2_202612271444533_V6_Nvidia.bin"));
        if (QFile::exists(v6)) {
            modelPath = QDir::cleanPath(v6);
        } else if (modelDir.exists()) {
            const QStringList bins = modelDir.entryList({QStringLiteral("*_Nvidia.bin")},
                                                        QDir::Files, QDir::Name);
            if (!bins.isEmpty())
                modelPath = QDir::cleanPath(modelDir.absoluteFilePath(bins.first()));
        }
    }
    if (modelPath.isEmpty()) {
        const QString msg = QStringLiteral("DL 模型文件不存在：请检查 detect/modelPath 与 data/1/ 目录");
        if (error) *error = msg;
        emit logMessage(msg, 2);
        return false;
    }
    if (!m_engine->setDetectModelPath(modelPath, error))
        return false;

    m_engine->setDetectMinScore(m_minScore, nullptr);

    // 视觉参数（算子：矩形检测 / 图像滤波 / 图像二值化）
    // 保存过配置则写进算子；没保存过则把算子当前真实值缓存到配置，让配置页显示生效值。
    if (cfg::visionSynced()) {
        QStringList applied;
        QStringList missing;
        m_engine->applyVisionParams(cfg::visionParams(), &applied, &missing);
        if (!applied.isEmpty())
            emit logMessage(QStringLiteral("已应用系统配置的视觉参数：%1")
                                .arg(applied.join(QStringLiteral("，"))), 0);
        if (!missing.isEmpty())
            emit logMessage(QStringLiteral("以下视觉参数未应用：%1")
                                .arg(missing.join(QStringLiteral("，"))), 1);
    } else {
        VisionParams current;
        QStringList missing;
        if (m_engine->readVisionParams(&current, &missing))
            cfg::cacheVisionParams(current);
    }
    emit logMessage(QStringLiteral("纯算子 SDK 引擎加载完成（不使用 .sol）：%1 个算子，模型：%2")
                        .arg(m_engine->moduleSummary().size())
                        .arg(QFileInfo(modelPath).fileName()), 0);
    cacheModelPath(m_engine->detectModelPath());
    cacheReady(m_engine->isLoaded());
    return m_engine->isLoaded();
}

// 就绪状态走缓存：主线程要频繁判断（按钮可用性、触发前校验），
// 不能每次都阻塞转发到检测线程
bool DetectionController::isReady() const
{
    QMutexLocker locker(&m_metaMutex);
    return m_readyCache;
}

void DetectionController::setMinScore(double score)
{
    m_minScore = score;
    if (!inWorker()) {
        QMetaObject::invokeMethod(
            this,
            [this, score]() {
                if (m_engine)
                    m_engine->setDetectMinScore(score, nullptr);
            },
            Qt::BlockingQueuedConnection);
        return;
    }
    if (m_engine)
        m_engine->setDetectMinScore(score, nullptr);
}

// ---------------------------------------------------------------------------
// 运行期切换模型：系统配置「方案 → 模型文件」选定后立即写入当前方案，
// 下一次检测即按新模型执行（无需重启程序/重新载入方案）。
// ---------------------------------------------------------------------------
bool DetectionController::applyModelPath(const QString &path, QString *error)
{
    if (!inWorker()) {
        bool ok = false;
        QString err;
        QMetaObject::invokeMethod(
            this, [this, &path, &ok, &err]() { ok = applyModelPath(path, &err); },
            Qt::BlockingQueuedConnection);
        if (error) *error = err;
        return ok;
    }

    auto fail = [&](const QString &message) {
        if (error) *error = message;
        emit logMessage(message, 1);
        return false;
    };

    if (!m_engine || !m_engine->isLoaded())
        return fail(QStringLiteral("模型未切换：检测引擎尚未就绪"));

    const QString raw = path.trimmed();
    if (raw.isEmpty()) {
        emit logMessage(QStringLiteral("模型文件已清空：继续使用当前模型"), 0);
        return true;
    }

    const QString abs = resolveAgainstAppDir(raw);
    if (!QFile::exists(abs))
        return fail(QStringLiteral("模型文件不存在：%1").arg(abs));

    QString engineError;
    if (!m_engine->setDetectModelPath(abs, &engineError))
        return fail(QStringLiteral("模型切换失败：%1").arg(
            engineError.isEmpty() ? QStringLiteral("DL 目标检测算子不可用") : engineError));

    emit logMessage(QStringLiteral("已切换缺陷检测模型：%1（下次检测生效）")
                        .arg(QFileInfo(abs).fileName()), 0);
    cacheModelPath(m_engine->detectModelPath());
    return true;
}

QString DetectionController::modelPath() const
{
    QMutexLocker locker(&m_metaMutex);
    return m_modelPathCache;
}

// 系统配置「方案」页 → 方案内模块参数（矩形检测 / 图像滤波 / 图像二值化）
bool DetectionController::applyVisionParams(const VisionParams &params, QStringList *applied,
                                           QStringList *missing)
{
    if (!inWorker()) {
        bool ok = false;
        QStringList okList;
        QStringList failList;
        QMetaObject::invokeMethod(
            this,
            [this, &params, &ok, &okList, &failList]() {
                ok = applyVisionParams(params, &okList, &failList);
            },
            Qt::BlockingQueuedConnection);
        if (applied) *applied = okList;
        if (missing) *missing = failList;
        return ok;
    }

    if (!m_engine || !m_engine->isLoaded()) {
        if (missing) *missing << QStringLiteral("检测引擎未就绪");
        return false;
    }
    QStringList ok;
    QStringList fail;
    const bool any = m_engine->applyVisionParams(params, &ok, &fail);
    if (applied) *applied = ok;
    if (missing) *missing = fail;
    if (!ok.isEmpty())
        emit logMessage(QStringLiteral("视觉参数已写入检测算子：%1").arg(ok.join(QStringLiteral("，"))), 0);
    if (!fail.isEmpty())
        emit logMessage(QStringLiteral("以下参数未生效：%1")
                            .arg(fail.join(QStringLiteral("，"))), 1);
    return any;
}

bool DetectionController::readVisionParams(VisionParams *out, QStringList *missing)
{
    if (!inWorker()) {
        bool ok = false;
        VisionParams got;
        QStringList failList;
        QMetaObject::invokeMethod(
            this,
            [this, &ok, &got, &failList]() { ok = readVisionParams(&got, &failList); },
            Qt::BlockingQueuedConnection);
        if (out) *out = got;
        if (missing) *missing = failList;
        return ok;
    }

    if (!m_engine || !m_engine->isLoaded()) {
        if (missing) *missing << QStringLiteral("检测引擎未就绪");
        return false;
    }
    return m_engine->readVisionParams(out, missing);
}

// ---------------------------------------------------------------------------
// 异步检测：主线程只投递，SDK 全流程在检测线程里跑
// ---------------------------------------------------------------------------
int DetectionController::runAsync(const QStringList &imagePaths, const QString &trigger)
{
    const int id = ++m_requestSeq;
    m_cancelRequested.store(false, std::memory_order_release);
    m_busy.store(true, std::memory_order_release);
    emit busyChanged(true);

    QMetaObject::invokeMethod(
        this,
        [this, id, imagePaths, trigger]() {
            RunResult result = runOnce(imagePaths, trigger);
            m_busy.store(false, std::memory_order_release);
            emit busyChanged(false);
            emit runFinished(id, result);
        },
        Qt::QueuedConnection);
    return id;
}

void DetectionController::cancelAsync()
{
    m_cancelRequested.store(true, std::memory_order_release);
}

void DetectionController::releaseEngine()
{
    if (!inWorker()) {
        QMetaObject::invokeMethod(this, [this]() { shutdownInWorker(); },
                                  Qt::BlockingQueuedConnection);
        return;
    }
    shutdownInWorker();
}

void DetectionController::shutdownInWorker()
{
    if (m_workerShutdownDone)
        return;
    if (m_engine) {
        m_engine->shutdown();
        delete m_engine;
        m_engine = nullptr;
    }
    m_initialized = false;
    cacheReady(false);
    m_workerShutdownDone = true;
}

// ---------------------------------------------------------------------------
// T2：拼接图（横向大图）缺陷框 → 逐帧归属与原帧像素坐标
//
// 几何关系（见 runOnce 里旋转代码）：
//   左旋 -90°：Xl = y_s,  Yl = stitchW - x_s  → y_s = Xl,       x_s = stitchW - Yl
//   右旋 +90°：Xl = stitchH - y_s, Yl = x_s  → y_s = stitchH - Xl, x_s = Yl
//   不旋转  ：Xl = x_s, Yl = y_s
// 其中 (x_s,y_s) 为纵向拼接图坐标，(Xl,Yl) 为横向拼接图（送检/展示）坐标。
// 缺陷框按框中心 y_s 落到对应原始帧，再换算成该帧自身像素坐标。
// ---------------------------------------------------------------------------
static void assignFrameInfo(QVector<DetectionBox> *defects, const QVector<FrameMeta> &metas,
                            int stitchW, int stitchH, bool rotate90, bool rotateLeft)
{
    if (!defects || metas.isEmpty())
        return;
    for (DetectionBox &d : *defects) {
        const double cx = d.box.centerX, cy = d.box.centerY;
        const double bw = d.box.width, bh = d.box.height;

        // 横向大图框 → 纵向拼接图坐标（中心 + 半宽高）
        double yCenter = cy, xCenter = cx, yHalf = bh / 2.0, xHalf = bw / 2.0;
        if (rotate90) {
            if (rotateLeft) {
                yCenter = cx;
                xCenter = stitchW - cy;
            } else {
                yCenter = stitchH - cx;
                xCenter = cy;
            }
            yHalf = bw / 2.0;
            xHalf = bh / 2.0;
        }

        // 定位所属帧（框中心落在哪一帧；越界时落到最后覆盖它的帧）
        int fi = 0;
        for (int i = 0; i < metas.size(); ++i) {
            if (yCenter >= metas.at(i).yStart && yCenter < metas.at(i).yEnd) {
                fi = i;
                break;
            }
            if (yCenter >= metas.at(i).yEnd)
                fi = i;
        }
        const FrameMeta &m = metas.at(fi);
        d.frameIndex = fi + 1;
        d.frameName = m.file;

        double fx = xCenter - xHalf;
        double fy = yCenter - yHalf - m.yStart;
        double fw = xHalf * 2.0;
        double fh = yHalf * 2.0;
        // 裁剪到该帧有效像素范围
        if (m.origWidth > 0) {
            fx = qBound(0.0, fx, double(m.origWidth));
            fw = qMin(fw, double(m.origWidth) - fx);
        }
        if (m.usedHeight > 0) {
            fy = qBound(0.0, fy, double(m.usedHeight));
            fh = qMin(fh, double(m.usedHeight) - fy);
        }
        d.frameBox = QRectF(fx, fy, qMax(0.0, fw), qMax(0.0, fh));
    }
}

// ---------------------------------------------------------------------------
// 拼接：复用 VisionStitch 的 loadFrames + stitchQt。X 方向焊带位置贯通，
// 按文件名时间戳首尾相接（step=0），对齐高度后直接纵向拼接。
// ---------------------------------------------------------------------------
bool DetectionController::stitchFrames(const QStringList &paths, QImage *out,
                                        QStringList *usedPaths, QString *error,
                                        QVector<QImage> *framesOut, QVector<FrameMeta> *metasOut)
{
    if (paths.isEmpty()) {
        if (error) *error = QStringLiteral("没有可拼接的图像");
        return false;
    }

    QList<QImage> frames;
    QList<FrameMeta> metas;
    QString err;

    if (paths.size() == 1) {
        QImageReader reader(paths.first());
        reader.setAllocationLimit(0);
        reader.setDecideFormatFromContent(true);
        QImage img = reader.read();
        if (img.isNull()) {
            if (error) *error = reader.errorString();
            return false;
        }
        frames << img.convertToFormat(QImage::Format_Grayscale8);
        FrameMeta m;
        m.file = QFileInfo(paths.first()).fileName();
        m.origWidth = img.width();
        m.origHeight = img.height();
        m.usedHeight = img.height();
        metas << m;
    } else {
        // 先把本批帧读出来（解码互相独立，可并行），再统一高度后拼接。
        // 目标高度：配置 >0 时按配置裁切；=0 时取本批最大高度（自适应不同相机/ROI）。
        QVector<QImage> decoded(paths.size());
        QVector<int> origH(paths.size(), 0);
        QVector<int> origW(paths.size(), 0);
        QVector<bool> okFlag(paths.size(), false);

        // 解码是纯 CPU 的正交工作，多线程分摊（大图单帧解码就要几十毫秒）
        const int workers = qBound(1, QThread::idealThreadCount(), 8);
        QVector<int> todo;
        for (int i = 0; i < paths.size(); ++i)
            todo << i;
        std::atomic<int> cursor{0};
        auto decodeWorker = [&]() {
            for (;;) {
                const int i = cursor.fetch_add(1);
                if (i >= todo.size())
                    return;
                const int idx = todo[i];
                QImageReader reader(paths.at(idx));
                reader.setAllocationLimit(0);
                reader.setDecideFormatFromContent(true);
                QImage img = reader.read();
                if (img.isNull())
                    continue;
                decoded[idx] = img.convertToFormat(QImage::Format_Grayscale8);
                origW[idx] = img.width();
                origH[idx] = img.height();
                okFlag[idx] = true;
            }
        };
        QVector<QThread *> pool;
        for (int t = 0; t < workers && t < todo.size(); ++t) {
            auto *th = QThread::create(decodeWorker);
            pool << th;
            th->start();
        }
        for (QThread *th : pool) {
            th->wait();
            delete th;
        }

        int targetH = m_uniformHeight;
        if (targetH <= 0) {
            for (int i = 0; i < decoded.size(); ++i)
                if (okFlag[i])
                    targetH = qMax(targetH, decoded[i].height());
        }

        for (int i = 0; i < decoded.size(); ++i) {
            if (!okFlag[i])
                continue;
            QImage g = decoded[i];
            if (m_uniformHeight > 0 && g.height() != targetH) {
                QImage dst(g.width(), targetH, QImage::Format_Grayscale8);
                dst.fill(0);
                if (g.height() > targetH) {
                    const int top = (g.height() - targetH) / 2;
                    for (int y = 0; y < targetH; ++y)
                        memcpy(dst.scanLine(y), g.constScanLine(top + y), g.width());
                } else {
                    // 自动高度下不会走到这里；显式配置时才补黑边对齐
                    const int top = (targetH - g.height()) / 2;
                    for (int y = 0; y < g.height(); ++y)
                        memcpy(dst.scanLine(top + y), g.constScanLine(y), g.width());
                }
                g = dst;
            }
            FrameMeta m;
            m.file = QFileInfo(paths.at(i)).fileName();
            m.origWidth = origW[i];
            m.origHeight = origH[i];
            m.usedHeight = g.height();
            frames << g;
            metas << m;
        }
    }

    if (frames.isEmpty()) {
        if (error) *error = QStringLiteral("所有图像解码失败");
        return false;
    }

    if (usedPaths) {
        usedPaths->clear();
        for (const FrameMeta &m : metas)
            usedPaths->append(m.file);
    }

    if (framesOut)
        *framesOut = frames;

    // T2：回传逐帧布局（yStart/yEnd 为纵向拼接图坐标），供缺陷逐帧归属
    Stitcher::computeLayout(&metas, 0);
    if (metasOut) {
        metasOut->clear();
        for (const FrameMeta &m : metas)
            metasOut->append(m);
    }

    if (!Stitcher::stitchQt(frames, 0, out, &err)) {
        if (error) *error = err;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 缺陷类别映射与优先级
// 优先级（PDF）：破片 > 焊带缺失 > 焊带滑移（前/后溜）> 焊带偏移
// 模型标签里的「（前）/（后）」等后缀统一归并到四类，见 defectnames.h
// ---------------------------------------------------------------------------
QString DetectionController::mapLabelToDefect(const QString &labelName) const
{
    return canonicalDefectName(labelName);
}

int DetectionController::defectPriority(const QString &defect) const
{
    if (defect == QStringLiteral("破片")) return 4;
    if (defect == QStringLiteral("焊带缺失")) return 3;
    if (defect == QStringLiteral("焊带滑移")) return 2;
    if (defect == QStringLiteral("焊带偏移")) return 1;
    return 0;
}

QString DetectionController::saveDirAbs(const QString &sub) const
{
    if (sub.isEmpty())
        return QDir::cleanPath(m_resRoot);
    if (QFileInfo(sub).isAbsolute())
        return QDir::cleanPath(sub);
    return QDir::cleanPath(m_resRoot + QLatin1Char('/') + sub);
}

DetectionController::RunResult DetectionController::runOnce(
    const QStringList &imagePaths, const QString &trigger)
{
    Q_UNUSED(trigger)   // 2.0：算子流程由代码直接驱动，触发字符串仅保留接口兼容
    RunResult result;
    QElapsedTimer timer;
    timer.start();

    if (!isReady()) {
        result.error = QStringLiteral("VM 方案未加载");
        return result;
    }

    // 1. 分批：每 detect/framesPerStitch（默认 4）帧拼成一片，逐片送检；
    //    关闭拼接或只有 1 帧时按单片处理。
    //    帧数除不尽时按「均衡分配」而不是「4+1」：5 帧 → 3+2。
    //    过短的单帧片（如 1 帧）在高分辨率模型上容易报 0xE0000510，均衡切分可避开。
    QVector<QStringList> batches;
    if (!m_stitchEnabled || imagePaths.size() <= 1) {
        batches << QStringList{imagePaths.value(0)};
    } else {
        const int per = qMax(1, m_framesPerStitch);
        const int n = imagePaths.size();
        const int pieces = qMax(1, (n + per - 1) / per);
        const int base = n / pieces;
        const int rem = n % pieces;
        int offset = 0;
        for (int i = 0; i < pieces; ++i) {
            const int take = base + (i < rem ? 1 : 0);
            batches << imagePaths.mid(offset, take);
            offset += take;
        }
    }
    emit logMessage(QStringLiteral("分批拼接：每 %1 帧拼一片，共 %2 帧 → %3 片")
                        .arg(qMax(1, m_framesPerStitch))
                        .arg(imagePaths.size())
                        .arg(batches.size()), 0);

    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss_zzz"));
    QDir().mkpath(m_resRoot + QStringLiteral("/拼接"));

    // 2.0 纯算子 SDK：图像以 IMvdImage 内存直送，不再写临时 BMP / 不再走 .sol 流程
    QVector<DetectionController::PieceResult> pieces;
    QStringList usedNames;
    int failedBatches = 0;

    // 2. 逐片：拼接 → 旋转 90° 送检 → 缺陷框反算回本片坐标
    for (int bi = 0; bi < batches.size(); ++bi) {
        // 用户点了「停止检测」：不再开新片，已完成的片照常返回给界面
        if (m_cancelRequested.load(std::memory_order_acquire)) {
            result.cancelled = true;
            emit logMessage(QStringLiteral("检测已停止：完成 %1/%2 片，未开始的不再送检")
                                .arg(bi).arg(batches.size()), 1);
            break;
        }
        const QStringList &sub = batches.at(bi);
        // 序列号从 1 开始：一次拼接 = 一条独立结果，不再合并成一张大图
        const QString batchTag = QStringLiteral("序列 %1/%2（%3 帧）")
                                     .arg(bi + 1).arg(batches.size()).arg(sub.size());

        QImage piece;
        QVector<FrameMeta> pieceMetas;   // T2：本片逐帧布局
        if (m_stitchEnabled && sub.size() > 1) {
            QStringList subNames;
            QString stitchErr;
            if (!stitchFrames(sub, &piece, &subNames, &stitchErr, nullptr, &pieceMetas)) {
                emit logMessage(batchTag + QStringLiteral("拼接失败，跳过：%1").arg(stitchErr), 1);
                continue;
            }
            usedNames += subNames;
        } else {
            QImageReader reader(sub.value(0));
            reader.setAllocationLimit(0);
            reader.setDecideFormatFromContent(true);
            piece = reader.read();
            if (piece.isNull()) {
                emit logMessage(batchTag + QStringLiteral("读取失败，跳过：%1")
                                                  .arg(reader.errorString()), 1);
                continue;
            }
            usedNames << QFileInfo(sub.value(0)).fileName();
            FrameMeta m;
            m.file = QFileInfo(sub.value(0)).fileName();
            m.origWidth = piece.width();
            m.origHeight = piece.height();
            m.usedHeight = piece.height();
            m.yStart = 0;
            m.yEnd = piece.height();
            pieceMetas.append(m);
        }
        const QString inputName = pieceMetas.isEmpty()
                                      ? QFileInfo(sub.value(0)).completeBaseName()
                                      : QFileInfo(pieceMetas.first().file).completeBaseName();

        // 拼接结果是竖拍长条；.sol 的 ROI 口径与模型训练口径都是「横向长条」，
        // 所以拼接完成后立即左旋 90° 变成横向大图：
        //   · 送检用的就是这张横向图（不再额外旋转）
        //   · 展示、缺陷小图、历史详情、落盘也全部用这张横向图
        //   · 缺陷框本身就在横向图坐标系里，无需再反算
        QImage modelImage = piece;
        if (m_rotate90) {
            QTransform rot;
            rot.rotate(m_rotateLeft ? -90 : 90);
            const QRectF bounds = rot.mapRect(QRectF(piece.rect()));
            const QTransform toLandscape =
                rot * QTransform::fromTranslate(-bounds.x(), -bounds.y());
            modelImage = piece.transformed(toLandscape);
        }
        emit logMessage(QStringLiteral("%1拼接完成 %2×%3 → %4 %5×%6")
                            .arg(batchTag)
                            .arg(piece.width()).arg(piece.height())
                            .arg(m_rotate90 ? (m_rotateLeft ? QStringLiteral("左旋 90°")
                                                            : QStringLiteral("右旋 90°"))
                                            : QStringLiteral("不旋转"))
                            .arg(modelImage.width()).arg(modelImage.height()), 0);

        QVector<DetectionBox> allDefects;
        const qint64 batchStart = timer.elapsed();
        bool batchUnreliable = false;
        QString issue;

        // 2.0 纯算子 SDK：一次调用跑完
        //   图像滤波 → 图像二值化 → 矩形检测 → DL目标检测（流程对应 001.sol 中启用的模块）
        // 不再有原来的三级取数降级；DL 阶段异常时判「检测异常、结果不可信」，不记成 OK。
        FrameResult frame;
        QString why;
        const bool ran = m_engine->detect(modelImage, &frame, &why);
        const bool got = ran && frame.hasDetect && frame.moduleErrors.isEmpty();

        if (got) {
            // T2：把横向拼接图上的缺陷框归属到原始帧（frameIndex / frameName / frameBox）
            assignFrameInfo(&frame.detections, pieceMetas, piece.width(), piece.height(),
                            m_rotate90, m_rotateLeft);
            allDefects = frame.detections;
            QStringList detail;
            for (const DetectionBox &d : frame.detections) {
                detail << QStringLiteral("%1 %2%（帧%3）").arg(d.labelName)
                              .arg(d.confidence * 100.0, 0, 'f', 1)
                              .arg(d.frameIndex > 0 ? d.frameIndex : 0);
            }
            emit logMessage(
                QStringLiteral("%1检测完成：%2 个缺陷框%3，耗时 %4 ms")
                    .arg(batchTag)
                    .arg(frame.detections.size())
                    .arg(detail.isEmpty() ? QString()
                                          : QStringLiteral("（") + detail.join(QStringLiteral("，")) + QStringLiteral("）"))
                    .arg(frame.elapsedMs, 0, 'f', 1), 0);
        } else {
            // DL 算子异常 / 模型未就绪：不能记成「无缺陷 OK」，也不能留成「NG 但缺陷为 0」
            allDefects.clear();
            batchUnreliable = true;
            ++failedBatches;
            issue = !why.isEmpty() ? why
                                   : (frame.error.isEmpty()
                                          ? frame.moduleErrors.join(QStringLiteral("；"))
                                          : frame.error);
            if (issue.isEmpty())
                issue = QStringLiteral("DL 目标检测执行失败");
            emit logMessage(batchTag + QStringLiteral("检测异常，本片结果不可信：%1").arg(issue), 2);
        }

        emit logMessage(QStringLiteral("%1耗时 %2 ms，缺陷 %3 个%4")
                            .arg(batchTag)
                            .arg(timer.elapsed() - batchStart)
                            .arg(allDefects.size())
                            .arg(batchUnreliable ? QStringLiteral("（检测异常，结果不可信）")
                                                 : QString()),
                        batchUnreliable ? 2 : (allDefects.isEmpty() ? 0 : 1));

        DetectionController::PieceResult pr;
        pr.index = bi + 1;
        pr.inputName = inputName;
        pr.image = modelImage;
        // 上屏直接用原图：画布控件会按当前缩放自己取样（缩小时逐级降采样并缓存，
        // 放大/1:1 时只取可见区域），不再需要在这里预缩一份 —— 预缩到 6000 宽会让
        // 放大查看时只剩 40% 分辨率，现场反馈「拼接图很模糊」就是这个原因。
        pr.displayImage = modelImage;
        pr.defects = allDefects;
        pr.unreliable = batchUnreliable;
        pr.frames = sub.size();
        pr.issue = issue;
        pr.elapsedMs = timer.elapsed() - batchStart;
        pr.verdict = (allDefects.isEmpty() && !batchUnreliable)
                         ? QStringLiteral("OK") : QStringLiteral("NG");
        pieces << pr;
    }

    if (pieces.isEmpty()) {
        result.error = QStringLiteral("无可检测图像");
        return result;
    }

    // 3. 每个序列各自成条：不再把多片纵向拼成一张大图。
    //    序列内就是一片完整的横向图，展示/落盘/历史详情都用这一张。
    //    result.pieces 在落盘之后再赋值，否则拿不到各序列的拼接图路径。
    result.batches = pieces.size();
    result.framesUsed = usedNames.size();
    result.failedBatches = failedBatches;

    // 兼容字段：整体结论取「任一片 NG 则 NG」，缺陷取合集，首片图像/路径给旧调用
    int allCount = 0;
    for (const DetectionController::PieceResult &pr : pieces) {
        result.defects += pr.defects;
        allCount += pr.defects.size();
    }
    result.stitchedImage = pieces.first().image;
    result.verdict = (allCount == 0 && failedBatches == 0)
                         ? QStringLiteral("OK") : QStringLiteral("NG");

    result.elapsedMs = timer.elapsed();

    // 4. 逐序列落盘：拼接图 + 结果图
    //    T4：按评分细则对齐 —— res/OK 与 res/NG/<缺陷类别>/ 子目录，
    //        结果文件名「输入图像名_缺陷名称.bmp」（OK 为「输入图像名_OK.bmp」），BMP 无损格式。
    //        「输入图像名」取本序列第一帧的文件名（去扩展名）；
    //        拼接大图仍存 res/拼接/<时间戳>_s<n>_stitched.jpg 供历史详情查看（内部用）。
    const int originQuality = cfg::originQuality();
    for (DetectionController::PieceResult &pr : pieces) {
        const QString tag = QStringLiteral("s%1").arg(pr.index);   // 仅拼接/渲染内部文件用
        const QString pieceStitched = m_resRoot + QStringLiteral("/拼接/") + stamp
            + QStringLiteral("_s%1_stitched.jpg").arg(pr.index);
        if (pr.image.save(pieceStitched, "JPG", originQuality))
            pr.stitchedPath = pieceStitched;

        const QString stem = pr.inputName.trimmed().isEmpty()
                                 ? QStringLiteral("image") : pr.inputName.trimmed();
        const bool isOk = (pr.verdict == QStringLiteral("OK"));
        if (pr.unreliable) {
            // 推理失败/结果不可信：不写 OK，单独归档到 NG/检测异常 待人工复核
            if (cfg::saveNgOrigin()) {
                const QString dir = saveDirAbs(cfg::ngOriginDir()) + QStringLiteral("/检测异常");
                QDir().mkpath(dir);
                pr.image.save(dir + QLatin1Char('/') + stem + QStringLiteral("_检测异常.bmp"), "BMP");
            }
        } else if (isOk) {
            if (cfg::saveOkOrigin()) {
                const QString dir = saveDirAbs(cfg::okOriginDir());
                QDir().mkpath(dir);
                pr.image.save(dir + QLatin1Char('/') + stem + QStringLiteral("_OK.bmp"), "BMP");
            }
        } else if (cfg::saveNgOrigin()) {
            // 按缺陷类别分目录（同一片多个同类缺陷只写一张）
            QStringList writtenClasses;
            for (const DetectionBox &d : pr.defects) {
                const QString defect = mapLabelToDefect(d.labelName);
                if (writtenClasses.contains(defect))
                    continue;
                writtenClasses << defect;
                const QString dir = saveDirAbs(cfg::ngOriginDir()) + QLatin1Char('/') + defect;
                QDir().mkpath(dir);
                pr.image.save(dir + QLatin1Char('/') + stem + QLatin1Char('_')
                                  + defect + QStringLiteral(".bmp"),
                              "BMP");
            }
        }

        // 渲染图（内部复盘用，JPG）：把缺陷框画到拼接图上单独存一份
        const bool wantRender = isOk ? cfg::saveOkRender() : cfg::saveNgRender();
        if (wantRender) {
            const QImage rendered = renderPiece(pr.image, pr.defects, pr.index);
            if (!rendered.isNull()) {
                const QString dir = saveDirAbs(isOk ? cfg::okRenderDir() : cfg::ngRenderDir());
                QDir().mkpath(dir);
                rendered.save(dir + QLatin1Char('/') + stamp + QLatin1Char('_') + tag
                                  + (isOk ? QStringLiteral("_OK_渲染.jpg")
                                          : QStringLiteral("_NG_渲染.jpg")),
                              "JPG", cfg::renderQuality());
            }
        }
    }

    if (!pieces.isEmpty())
        result.stitchedPath = pieces.first().stitchedPath;

    // 落盘完成后再交出逐序列结果（含各自的拼接图路径）
    result.pieces = pieces;

    result.ok = true;
    return result;
}
