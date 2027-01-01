#include "imagebrowser.h"

#include "appsettings.h"
#include "dialogs.h"
#include "widgets.h"

#include <QAction>
#include <QCollator>
#include <QContextMenuEvent>
#include <QDir>
#include <QElapsedTimer>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QImageReader>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QToolButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>

namespace {

const QSize kThumbSize(168, 112);  // 缩略图缓存尺寸
const QSize kStripIconSize(107, 75);
const QSize kStripItemSize(115, 81);
const int kStripGap = 5;

// 缩略图绘制：深色小井 + 选中橙色描边（进阶版 UI 稿：槽位直接坐在灰色分区带上）
class ThumbDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *p, const QStyleOptionViewItem &opt,
               const QModelIndex &index) const override
    {
        p->save();
        p->setRenderHint(QPainter::Antialiasing, false);

        const bool selected = opt.state & QStyle::State_Selected;
        const bool hovered = opt.state & QStyle::State_MouseOver;
        const QRectF r = QRectF(opt.rect);

        p->setPen(Qt::NoPen);
        p->setBrush(QColor("#19191A"));
        p->drawRect(r);

        const QPixmap pm = index.data(Qt::DecorationRole).value<QPixmap>();
        if (!pm.isNull()) {
            const QRectF content = r.adjusted(3, 3, -3, -3);
            const QPixmap scaled = pm.scaled(content.size().toSize(),
                                             Qt::KeepAspectRatio,
                                             Qt::SmoothTransformation);
            p->drawPixmap(QPointF(content.center().x() - scaled.width() / 2.0,
                                  content.center().y() - scaled.height() / 2.0),
                          scaled);
        }

        if (selected) {
            p->setBrush(Qt::NoBrush);
            p->setPen(QPen(QColor("#F76900"), 2));
            p->drawRect(r.adjusted(1, 1, -1, -1));
        } else if (hovered) {
            p->setBrush(Qt::NoBrush);
            p->setPen(QPen(QColor("#F76900"), 1));
            p->drawRect(r.adjusted(0.5, 0.5, -0.5, -0.5));

            // hover 时左上「查看」、右上「删除」两个小按钮（资源板规范）
            p->setRenderHint(QPainter::Antialiasing, true);
            const QRectF viewBtn(r.left() + 3, r.top() + 3, 20, 20);
            const QRectF delBtn(r.right() - 23, r.top() + 3, 20, 20);
            p->setPen(Qt::NoPen);
            p->setBrush(QColor(24, 26, 31, 205));
            p->drawEllipse(viewBtn);
            p->drawEllipse(delBtn);
            // 「查看/放大」直接用资源板切图（放大.png），不再自绘
            const QPixmap zoomIcon = uiPixmap(QStringLiteral("ic_zoom.png"));
            if (!zoomIcon.isNull()) {
                p->drawPixmap(QRectF(viewBtn.center().x() - 8, viewBtn.center().y() - 8,
                                     16, 16).toRect(), zoomIcon);
            }
            makeToolIcon(ToolIcon::Trash, 13, QColor("#E6EAF0"))
                .paint(p, QRectF(delBtn.center().x() - 6.5, delBtn.center().y() - 6.5,
                                 13, 13).toRect());
        }
        p->restore();
    }
};

// 让父级能接管拖拽：录像条本身不接受 drop
class ThumbStrip : public QListWidget
{
public:
    explicit ThumbStrip(QWidget *parent = nullptr) : QListWidget(parent)
    {
        setAcceptDrops(false);
    }
};

// 空列表时的占位槽（与设计稿一致：一排空缩略图槽）
class EmptySlotBackdrop : public QWidget
{
public:
    explicit EmptySlotBackdrop(QWidget *parent = nullptr) : QWidget(parent)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        // 撑满缩略图条容器宽度：空状态应按设计稿铺满整排空槽（6 格，最右一格贴边裁切）
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setFixedHeight(kStripItemSize.height());
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        // 底为灰色分区带，槽位是深色空井（与进阶版 UI 稿空状态一致）
        p.fillRect(rect(), QColor("#30333B"));

        const int w = kStripItemSize.width();
        const int h = kStripItemSize.height();
        p.setPen(Qt::NoPen);
        p.setBrush(QColor("#19191A"));
        int x = 0;
        while (x < width()) {
            p.drawRect(QRect(x, 0, qMin(w, width() - x), qMin(h, height())));
            x += w + kStripGap;
        }
    }
};

} // namespace

LocalImageBrowser::LocalImageBrowser(QWidget *parent)
    : QWidget(parent)
{
    setObjectName("localImagePanel");
    // 自定义 QWidget 子类需显式开启样式表背景绘制
    setAttribute(Qt::WA_StyledBackground, true);
    setAcceptDrops(true);

    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(18, 0, 0, 0);
    v->setSpacing(0);

    v->addWidget(buildToolbar(this));

    // 缩略图条 + 空状态提示（叠放在同一格）
    auto *stripHolder = new QWidget(this);
    stripHolder->setFixedHeight(kStripItemSize.height() + 20);   // 缩略图条 + 20 高滑动条条带
    auto *holderLayout = new QGridLayout(stripHolder);
    holderLayout->setContentsMargins(0, 0, 0, 0);
    holderLayout->setSpacing(0);

    m_backdrop = new EmptySlotBackdrop(stripHolder);
    m_strip = new ThumbStrip(stripHolder);
    m_strip->setObjectName("filmstrip");
    m_strip->setViewMode(QListView::IconMode);
    m_strip->setFlow(QListView::LeftToRight);
    m_strip->setWrapping(false);
    m_strip->setResizeMode(QListView::Adjust);
    m_strip->setMovement(QListView::Static);
    m_strip->setUniformItemSizes(true);
    m_strip->setSelectionMode(QAbstractItemView::SingleSelection);
    m_strip->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_strip->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_strip->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_strip->setIconSize(kStripIconSize);
    m_strip->setGridSize(kStripItemSize + QSize(kStripGap, 0));
    m_strip->setSpacing(0);
    m_strip->setMouseTracking(true);
    m_strip->setFocusPolicy(Qt::StrongFocus);
    m_strip->setItemDelegate(new ThumbDelegate(m_strip));
    m_strip->setContextMenuPolicy(Qt::CustomContextMenu);
    m_strip->setFixedHeight(kStripItemSize.height());
    // 缩略图条支持左右滑动切换（触屏 / 鼠标拖拽）
    m_strip->setToolTip(QStringLiteral("点击切换图像 · 左右滑动或滚轮可切到上一张 / 下一张"));
    if (m_strip->viewport())
        m_strip->viewport()->setCursor(Qt::OpenHandCursor);

    // 空状态提示改由画布占位语承担，缩略图条保持 UI 稿的干净空槽
    m_hint = new QLabel(QStringLiteral("尚未导入图像"), stripHolder);
    m_hint->setObjectName("stripHint");
    m_hint->setAlignment(Qt::AlignCenter);
    m_hint->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_hint->hide();

    holderLayout->addWidget(m_backdrop, 0, 0);
    holderLayout->addWidget(m_strip, 0, 0);

    // 缩略图条下方滑动条（设计稿 1.2：122×14 pill 轨道 #2E3139 + 8 高滑块 #474B54），
    // 与缩略图条横向滚动双向同步
    m_scrollIndicator = new PillScrollBar(stripHolder);
    // 设计稿 1.1/1.2：缩略图条滑动条默认停靠在容器左起约 30% 处，可在整条容器上自由左右滑移
    m_scrollIndicator->setRestRatio(0.30);
    holderLayout->addWidget(m_scrollIndicator, 1, 0);
    auto *stripSb = m_strip->horizontalScrollBar();
    connect(stripSb, &QScrollBar::valueChanged, this, [this](int) { syncScrollIndicator(); });
    connect(stripSb, &QScrollBar::rangeChanged, this, [this](int, int) { syncScrollIndicator(); });
    connect(m_scrollIndicator, &PillScrollBar::positionChanged, this, [stripSb](int pos) {
        stripSb->setValue(pos);
    });
    syncScrollIndicator();
    v->addWidget(stripHolder);

    connect(m_strip, &QListWidget::currentRowChanged, this, [this](int row) {
        if (m_syncing || row < 0 || row >= m_visible.size())
            return;
        setCurrentIndex(m_visible.at(row));
    });
    connect(m_strip, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        showContextMenu(m_strip->viewport()->mapToGlobal(pos));
    });
    // 双击缩略图 = 点「查看」：打开放大查看浮层
    connect(m_strip, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *item) {
        if (item)
            emit previewRequested();
    });

    // 快捷键：Ctrl+O 导入 / Ctrl+S 导出 / Del 移除
    auto addShortcut = [this](const QKeySequence &seq, void (LocalImageBrowser::*slot)()) {
        auto *sc = new QShortcut(seq, this);
        sc->setContext(Qt::WindowShortcut);
        connect(sc, &QShortcut::activated, this, slot);
    };
    addShortcut(QKeySequence::Open, &LocalImageBrowser::importImages);
    addShortcut(QKeySequence::Save, &LocalImageBrowser::exportCurrent);
    addShortcut(QKeySequence::Delete, &LocalImageBrowser::removeCurrent);

    m_strip->installEventFilter(this);
    if (m_strip->viewport())
        m_strip->viewport()->installEventFilter(this);
    updateEmptyState();
    syncUi();
}

QWidget *LocalImageBrowser::buildToolbar(QWidget *parent)
{
    auto *bar = new QWidget(parent);
    bar->setFixedHeight(42);
    auto *h = new QHBoxLayout(bar);
    h->setContentsMargins(0, 0, 18, 0);
    h->setSpacing(8);

    auto *title = new QLabel(QStringLiteral("本地图像"), bar);
    title->setObjectName("localImageTitle");

    // 「上一张 / 下一张」：按设计稿 18:8009 的层次重构——外层 156×28 内并排两个 74×28 按钮
    // （间距 8）；左按钮 = 左箭头图标(24×24, nav_prev.png) + 文案，右按钮 = 文案 + 右箭头图标(nav_next.png)
    // 按钮底 #4D535E / 描边 #505563 / 圆角 2，文字 Microsoft YaHei UI 12px #D9D9D9
    auto *navPair = new QWidget(bar);
    auto *navLay = new QHBoxLayout(navPair);
    navLay->setContentsMargins(0, 0, 0, 0);
    navLay->setSpacing(8);
    m_prevButton = new StripNavButton(uiPixmap(QStringLiteral("nav_prev.png")),
                                      QStringLiteral("上一张"), true, navPair);
    m_prevButton->setToolTip(QStringLiteral("上一张（← / 滚轮向上）"));
    m_nextButton = new StripNavButton(uiPixmap(QStringLiteral("nav_next.png")),
                                      QStringLiteral("下一张"), false, navPair);
    m_nextButton->setToolTip(QStringLiteral("下一张（→ / 滚轮向下）"));
    navLay->addWidget(m_prevButton);
    navLay->addWidget(m_nextButton);

    m_indexLabel = new QLabel(QStringLiteral("当前图像 0/0"), bar);
    m_indexLabel->setObjectName("indexLabel");

    m_addButton = new QToolButton(bar);
    m_addButton->setObjectName("stripIconButton");
    m_addButton->setIcon(uiIcon("canvas_add.png"));
    m_addButton->setIconSize(QSize(18, 18));
    m_addButton->setFixedSize(26, 24);
    m_addButton->setCursor(Qt::PointingHandCursor);
    m_addButton->setToolTip(QStringLiteral("添加图片（可多选，Ctrl+O），也可拖拽文件/文件夹"));

    m_folderButton = new QToolButton(bar);
    m_folderButton->setObjectName("stripIconButton");
    m_folderButton->setIcon(uiIcon("canvas_add_dir.png"));
    m_folderButton->setIconSize(QSize(18, 18));
    m_folderButton->setFixedSize(26, 24);
    m_folderButton->setCursor(Qt::PointingHandCursor);
    m_folderButton->setToolTip(QStringLiteral("导入整个文件夹"));

    m_clearButton = new QToolButton(bar);
    m_clearButton->setObjectName("stripIconButton");
    m_clearButton->setIcon(uiIcon("canvas_delete.png"));
    m_clearButton->setIconSize(QSize(18, 18));
    m_clearButton->setFixedSize(26, 24);
    m_clearButton->setCursor(Qt::PointingHandCursor);
    m_clearButton->setToolTip(QStringLiteral("清空本地图像列表"));

    h->addWidget(title);
    h->addSpacing(6);
    h->addWidget(navPair);
    h->addSpacing(10);
    h->addWidget(m_indexLabel);
    h->addStretch();
    h->addWidget(m_addButton);
    h->addWidget(m_folderButton);
    h->addWidget(m_clearButton);

    connect(m_prevButton, &QAbstractButton::clicked, this, &LocalImageBrowser::goPrev);
    connect(m_nextButton, &QAbstractButton::clicked, this, &LocalImageBrowser::goNext);
    connect(m_addButton, &QToolButton::clicked, this, &LocalImageBrowser::importImages);
    connect(m_folderButton, &QToolButton::clicked, this, &LocalImageBrowser::importFolder);
    connect(m_clearButton, &QToolButton::clicked, this, &LocalImageBrowser::clearAll);

    return bar;
}

// ---------------------------------------------------------------- 数据装载

QStringList LocalImageBrowser::imageFilters()
{
    return {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
            QStringLiteral("bmp"), QStringLiteral("tif"), QStringLiteral("tiff")};
}

bool LocalImageBrowser::isImageFile(const QString &path)
{
    return imageFilters().contains(QFileInfo(path).suffix().toLower());
}

namespace {

const int kMaxScanDepth = 32;   // 防御性深度上限，避免异常目录链接导致无限递归

// 按文件名自然排序（img_2 在 img_10 之前）
void naturalSortByFileName(QStringList *files, const QCollator &collator)
{
    std::sort(files->begin(), files->end(), [&collator](const QString &a, const QString &b) {
        return collator.compare(QFileInfo(a).fileName(), QFileInfo(b).fileName()) < 0;
    });
}

// 一个有图片的目录（一个样本组）
struct ImageDirGroup
{
    QString   dirPath;
    QStringList images;
};

// 递归收集目录树中「直接包含图片的目录」：
//   顺序 = 当前目录的直接图片（自然排序）→ 子目录（按名称自然排序）再递归；
//   这样嵌套导入时每个子文件夹的图片连续成组、组间顺序稳定。
void collectImageDirGroups(const QDir &dir, const QCollator &collator,
                           QVector<ImageDirGroup> *groups, int depth = 0)
{
    if (depth > kMaxScanDepth)
        return;

    QStringList local;
    const QFileInfoList files = dir.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::NoSort);
    for (const QFileInfo &fi : files) {
        if (LocalImageBrowser::isImageFile(fi.fileName()))
            local << fi.absoluteFilePath();
    }
    naturalSortByFileName(&local, collator);
    if (!local.isEmpty())
        groups->append(ImageDirGroup{dir.absolutePath(), local});

    QFileInfoList subDirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks,
                                              QDir::NoSort);
    std::sort(subDirs.begin(), subDirs.end(),
              [&collator](const QFileInfo &a, const QFileInfo &b) {
                  return collator.compare(a.fileName(), b.fileName()) < 0;
              });
    for (const QFileInfo &sd : subDirs)
        collectImageDirGroups(QDir(sd.absoluteFilePath()), collator, groups, depth + 1);
}

} // namespace

QStringList LocalImageBrowser::scanSourceFrames(const QString &rootDir, int framesPerStitch,
                                                int *validGroups, int *skippedGroups,
                                                QStringList *skippedNames)
{
    int vg = 0, sg = 0;
    QStringList sk;
    QStringList files;
    const QDir root(rootDir);
    if (!rootDir.isEmpty() && root.exists()) {
        QCollator collator;
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);

        QVector<ImageDirGroup> groups;
        collectImageDirGroups(root, collator, &groups);

        const QString rootCanonical = QDir::cleanPath(root.absolutePath());
        bool nested = false;
        for (const ImageDirGroup &g : groups) {
            if (QDir::cleanPath(g.dirPath).compare(rootCanonical, Qt::CaseInsensitive) != 0) {
                nested = true;
                break;
            }
        }

        if (!nested) {
            if (!groups.isEmpty())
                files = groups.first().images;
        } else {
            const int per = qMax(1, framesPerStitch);
            for (const ImageDirGroup &g : groups) {
                if (g.images.size() == per) {
                    files += g.images;
                    ++vg;
                } else {
                    ++sg;
                    const QString rel = root.relativeFilePath(g.dirPath);
                    sk << QStringLiteral("%1(%2张)").arg(rel.isEmpty() ? QStringLiteral(".") : rel)
                              .arg(g.images.size());
                }
            }
        }
    }
    if (validGroups) *validGroups = vg;
    if (skippedGroups) *skippedGroups = sg;
    if (skippedNames) *skippedNames = sk;
    return files;
}

QVector<int> LocalImageBrowser::visibleEntries(int camera) const
{
    QVector<int> out;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).camera == camera)
            out.append(i);
    }
    return out;
}

int LocalImageBrowser::countOfCamera(int camera) const
{
    return visibleEntries(camera).size();
}

QStringList LocalImageBrowser::pathsOfCamera(int camera) const
{
    QStringList out;
    for (const int i : visibleEntries(camera))
        out << m_entries.at(i).path;
    return out;
}

bool LocalImageBrowser::isEmpty() const
{
    return countOfCamera(m_camera) == 0;
}

int LocalImageBrowser::rowOf(int entryIndex) const
{
    return m_visible.indexOf(entryIndex);
}

void LocalImageBrowser::setCamera(int camera)
{
    camera = camera == 1 ? 1 : 0;
    if (camera == m_camera)
        return;
    m_camera = camera;
    m_current = -1;
    rebuildStrip();
    const QVector<int> vis = visibleEntries(m_camera);
    if (!vis.isEmpty()) {
        setCurrentIndex(vis.first());
    } else {
        syncUi();
        emit currentChanged(QPixmap(), QString());
    }
}

void LocalImageBrowser::appendPath(const QString &path)
{
    const QFileInfo info(path);
    if (!info.isFile() || !isImageFile(path))
        return;

    const QString canonical = info.canonicalFilePath();
    // 去重：同一相机下同一个文件（完整路径）不重复添加；
    // 嵌套数据集里不同子文件夹常有同名帧（如 Camera1 同名不同编号目录），必须都保留。
    for (const Entry &entry : m_entries) {
        if (entry.camera != m_camera)
            continue;
        if (entry.path == canonical)
            return;
    }

    // 大批量导入优化：这里只登记条目，不在 addPaths 主线程循环里解码整图缩略图；
    // 缩略图/尺寸由 loadThumbBatch() 在事件循环里分小批加载，界面不冻结。
    Entry entry;
    entry.path = canonical;
    entry.camera = m_camera;
    entry.thumbLoaded = false;
    m_entries.append(entry);
}

void LocalImageBrowser::addPaths(const QStringList &paths)
{
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);

    QStringList files;
    QString importRoot;              // 目录导入的根目录（用于下次对话框初值与相对路径提示）
    int nestedKeptDirs = 0;          // 嵌套模式：按序读入的子文件夹数
    int nestedSkippedDirs = 0;       // 嵌套模式：跳过的子文件夹数（图片数 ≠ 每片帧数）
    QStringList nestedSkippedNames;  // 跳过说明（前几个，避免提示过长）
    const int per = qMax(1, appSettings()->value(QStringLiteral("detect/framesPerStitch"), 4).toInt());

    for (const QString &raw : paths) {
        const QFileInfo info(raw);
        if (info.isDir()) {
            const QDir rootDir(info.absoluteFilePath());
            if (importRoot.isEmpty())
                importRoot = rootDir.absolutePath();

            QVector<ImageDirGroup> groups;
            collectImageDirGroups(rootDir, collator, &groups);

            // 「嵌套目录」判定：有图片的目录不只有被选中的根目录本身
            const QString rootCanonical = QDir::cleanPath(rootDir.absolutePath());
            bool nested = false;
            for (const ImageDirGroup &g : groups) {
                if (QDir::cleanPath(g.dirPath).compare(rootCanonical, Qt::CaseInsensitive) != 0) {
                    nested = true;
                    break;
                }
            }

            if (!nested) {
                // 兼容旧行为：选中的目录本身直接放图片、子文件夹无图片时，全部按平铺目录导入
                if (!groups.isEmpty())
                    files += groups.first().images;
            } else {
                // 嵌套目录：按序遍历每个子文件夹；每个子文件夹对应一条检测序列，
                // 仅保留图片数 == detect/framesPerStitch（默认 4）的子文件夹，
                // 其余（如 5 张的分类错误目录、渲染图目录）跳过并给出提示。
                for (const ImageDirGroup &g : groups) {
                    if (g.images.size() == per) {
                        files += g.images;
                        ++nestedKeptDirs;
                    } else {
                        ++nestedSkippedDirs;
                        const QString rel = rootDir.relativeFilePath(g.dirPath);
                        nestedSkippedNames << QStringLiteral("%1(%2张)")
                                                  .arg(rel.isEmpty() ? QStringLiteral(".") : rel)
                                                  .arg(g.images.size());
                    }
                }
            }
        } else if (info.isFile()) {
            if (isImageFile(info.fileName()))
                files.append(info.absoluteFilePath());
        }
    }

    if (files.isEmpty()) {
        if (nestedSkippedDirs > 0) {
            emit notify(QStringLiteral("未导入图像：%1 个子文件夹的图片数不等于每片帧数 %2")
                            .arg(nestedSkippedDirs)
                            .arg(per),
                        QStringLiteral("警告"));
        } else {
            emit notify(QStringLiteral("未导入新图像（目录为空或格式不支持）"), QStringLiteral("警告"));
        }
        return;
    }

    // 只有非目录导入（手动多选文件/拖入文件）才按文件名重排；
    // 目录导入（尤其嵌套）已排好「子文件夹顺序 → 子文件夹内文件名自然排序」，不能打乱。
    if (importRoot.isEmpty())
        naturalSortByFileName(&files, collator);

    const int before = m_entries.size();
    for (const QString &file : files)
        appendPath(file);

    const int added = m_entries.size() - before;
    if (added <= 0) {
        emit notify(QStringLiteral("未导入新图像（格式不支持或重复）"), QStringLiteral("警告"));
        return;
    }

    m_lastDir = importRoot.isEmpty() ? QFileInfo(files.first()).absolutePath() : importRoot;
    if (m_thumbCursor >= before)
        m_thumbCursor = before;      // 从新增条目开始分批补缩略图
    rebuildStrip();
    if (m_current < 0 && !isEmpty())
        setCurrentIndex(m_visible.first());
    else
        syncUi();
    scheduleThumbLoad();

    if (nestedKeptDirs > 0) {
        QString msg = QStringLiteral("已导入 %1 张图像到相机%2：按序读取 %3 个子文件夹")
                          .arg(added).arg(m_camera + 1).arg(nestedKeptDirs);
        if (nestedSkippedDirs > 0) {
            msg += QStringLiteral("，跳过 %1 个图片数≠%2 的子文件夹（%3%4）")
                       .arg(nestedSkippedDirs)
                       .arg(per)
                       .arg(nestedSkippedNames.mid(0, 3).join(QStringLiteral("、")))
                       .arg(nestedSkippedNames.size() > 3 ? QStringLiteral(" 等") : QString());
        }
        msg += QStringLiteral("，该相机共 %1 张").arg(countOfCamera(m_camera));
        emit notify(msg, QStringLiteral("信息"));
    } else {
        emit notify(QStringLiteral("已导入 %1 张图像到相机%2，该相机共 %3 张")
                        .arg(added).arg(m_camera + 1).arg(countOfCamera(m_camera)),
                    QStringLiteral("信息"));
    }
}

void LocalImageBrowser::importImages()
{
    const QString filter = QStringLiteral("图像文件 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff);;"
                                          "所有文件 (*.*)");
    const QStringList files = QFileDialog::getOpenFileNames(
        this, QStringLiteral("导入图像"), m_lastDir, filter);
    if (!files.isEmpty())
        addPaths(files);
}

void LocalImageBrowser::importFolder()
{
    const QString dir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("导入图像文件夹"), m_lastDir);
    if (!dir.isEmpty())
        addPaths({dir});
}

// ---------------------------------------------------------------- 浏览

QString LocalImageBrowser::currentPath() const
{
    if (m_current < 0 || m_current >= m_entries.size())
        return QString();
    return m_entries.at(m_current).path;
}

QPixmap LocalImageBrowser::currentPixmap() const
{
    const QString path = currentPath();
    if (path.isEmpty())
        return QPixmap();

    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QImage image = reader.read();
    return image.isNull() ? QPixmap() : QPixmap::fromImage(image);
}

void LocalImageBrowser::setCurrentIndex(int index)
{
    if (m_visible.isEmpty()) {
        m_current = -1;
        syncUi();
        return;
    }

    // 优先按 m_entries 下标定位；不属于当前相机时按条内序号夹取
    int row = m_visible.indexOf(index);
    if (row < 0)
        row = qBound(0, index, m_visible.size() - 1);

    const int target = m_visible.at(row);
    const bool changed = target != m_current;
    m_current = target;

    m_syncing = true;
    m_strip->setCurrentRow(row);
    if (QListWidgetItem *item = m_strip->item(row))
        m_strip->scrollToItem(item, QAbstractItemView::EnsureVisible);
    m_syncing = false;

    syncUi();
    if (changed)
        publishCurrent();
}

void LocalImageBrowser::goPrev()
{
    const int row = rowOf(m_current);
    if (row > 0)
        setCurrentIndex(m_visible.at(row - 1));
}

void LocalImageBrowser::goNext()
{
    const int row = rowOf(m_current);
    if (row >= 0 && row < m_visible.size() - 1)
        setCurrentIndex(m_visible.at(row + 1));
}

void LocalImageBrowser::publishCurrent()
{
    const QString path = currentPath();
    emit currentChanged(currentPixmap(), path);
    emit notify(path.isEmpty()
                    ? QStringLiteral("当前无图像")
                    : QStringLiteral("切换到第 %1/%2 张：%3")
                          .arg(m_current + 1)
                          .arg(m_entries.size())
                          .arg(QFileInfo(path).fileName()),
                QStringLiteral("信息"));
}

// ---------------------------------------------------------------- 导出/删除

void LocalImageBrowser::exportCurrent()
{
    const QString path = currentPath();
    if (path.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("导出图像"),
                                 QStringLiteral("当前没有可导出的图像。"));
        return;
    }

    const QFileInfo info(path);
    const QString suggested =
        QDir(m_lastDir.isEmpty() ? info.absolutePath() : m_lastDir)
            .filePath(info.completeBaseName() + QStringLiteral("_export.")
                      + (info.suffix().isEmpty() ? QStringLiteral("png") : info.suffix()));

    const QString target = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出当前图像"), suggested,
        QStringLiteral("PNG 图像 (*.png);;JPEG 图像 (*.jpg *.jpeg);;BMP 图像 (*.bmp);;TIFF 图像 (*.tif *.tiff)"));
    if (target.isEmpty())
        return;

    const QPixmap pixmap = currentPixmap();
    if (pixmap.isNull() || !pixmap.save(target)) {
        QMessageBox::warning(this, QStringLiteral("导出图像"),
                             QStringLiteral("导出失败，请检查目标路径或文件权限。"));
        emit notify(QStringLiteral("导出失败：%1").arg(target), QStringLiteral("错误"));
        return;
    }

    m_lastDir = QFileInfo(target).absolutePath();
    emit notify(QStringLiteral("已导出图像：%1").arg(QFileInfo(target).fileName()),
                QStringLiteral("信息"));
}

void LocalImageBrowser::exportAll()
{
    if (m_entries.isEmpty())
        return;

    const QString dir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("导出全部图像到文件夹"), m_lastDir);
    if (dir.isEmpty())
        return;

    int ok = 0;
    int skipped = 0;
    for (const Entry &entry : m_entries) {
        const QString target = QDir(dir).filePath(QFileInfo(entry.path).fileName());
        // 不覆盖源文件
        if (QFileInfo(target).absoluteFilePath() == QFileInfo(entry.path).absoluteFilePath()) {
            ++skipped;
            continue;
        }
        QImageReader reader(entry.path);
        reader.setAutoTransform(true);
        const QImage image = reader.read();
        if (image.isNull())
            continue;
        if (image.save(target))
            ++ok;
    }

    m_lastDir = dir;
    if (skipped > 0) {
        emit notify(QStringLiteral("已导出 %1 张图像到 %2；%3 张因目标目录与源目录相同已跳过")
                        .arg(ok).arg(QDir::toNativeSeparators(dir)).arg(skipped),
                    QStringLiteral("警告"));
        return;
    }
    emit notify(QStringLiteral("已导出 %1/%2 张图像到 %3")
                    .arg(ok).arg(m_entries.size()).arg(QDir::toNativeSeparators(dir)),
                ok == m_entries.size() ? QStringLiteral("信息") : QStringLiteral("警告"));
}

void LocalImageBrowser::removeCurrent()
{
    if (m_current < 0 || m_current >= m_entries.size())
        return;

    const int row = rowOf(m_current);
    const QString name = QFileInfo(m_entries.at(m_current).path).fileName();
    m_entries.removeAt(m_current);
    if (m_thumbCursor > m_current)
        --m_thumbCursor;
    m_current = -1;
    rebuildStrip();

    if (m_visible.isEmpty()) {
        syncUi();
        emit currentChanged(QPixmap(), QString());
    } else {
        const int nextRow = qBound(0, row < 0 ? 0 : row, m_visible.size() - 1);
        setCurrentIndex(m_visible.at(nextRow));
    }
    emit notify(QStringLiteral("已移除 %1").arg(name), QStringLiteral("信息"));
}

void LocalImageBrowser::clearAll()
{
    if (m_entries.isEmpty())
        return;

    const int total = m_entries.size();
    // 设计稿：点击清空后在界面中央弹出二次确认，确认后才清空全部图像
    if (!ConfirmDialog::ask(window(), QStringLiteral("清空确认"),
                            QStringLiteral("此操作将清空已导入的所有图像，确定清空吗？"),
                            QStringLiteral("确定")))
        return;

    m_entries.clear();
    m_thumbCursor = 0;
    m_current = -1;
    rebuildStrip();
    syncUi();
    emit currentChanged(QPixmap(), QString());
    emit notify(QStringLiteral("已清空本地图像列表（%1 张）").arg(total), QStringLiteral("信息"));
}

// ---------------------------------------------------------------- 视图同步

void LocalImageBrowser::scheduleThumbLoad()
{
    if (m_thumbScheduled)
        return;
    m_thumbScheduled = true;
    QTimer::singleShot(0, this, [this]() {
        m_thumbScheduled = false;
        loadThumbBatch();
    });
}

// 异步分批加载缩略图：每批控制在 ~24ms 内（至少 1 张），避免 356 张大图同步解码卡住界面。
// 缩略图只影响缩略图条显示；检测用的路径在 addPaths 时已全部登记。
void LocalImageBrowser::loadThumbBatch()
{
    if (m_entries.isEmpty()) {
        m_thumbCursor = 0;
        return;
    }
    if (m_thumbCursor < 0 || m_thumbCursor >= m_entries.size())
        m_thumbCursor = 0;

    QElapsedTimer budget;
    budget.start();
    int i = m_thumbCursor;
    bool loadedAny = false;
    for (; i < m_entries.size(); ++i) {
        Entry &entry = m_entries[i];
        if (entry.thumbLoaded)
            continue;

        QImageReader reader(entry.path);
        reader.setAutoTransform(true);
        const QSize source = reader.size();
        if (source.isValid() && source.width() > 0 && source.height() > 0)
            reader.setScaledSize(source.scaled(kThumbSize, Qt::KeepAspectRatio));
        const QImage thumb = reader.read();
        entry.thumb = thumb.isNull() ? QPixmap() : QPixmap::fromImage(thumb);
        entry.size = source.isValid() ? source : thumb.size();
        entry.thumbLoaded = true;
        loadedAny = true;

        // 只更新当前相机可见的条目（其它相机的缩略图等切页签 rebuildStrip 时取）
        const int row = m_visible.indexOf(i);
        if (row >= 0) {
            if (QListWidgetItem *item = m_strip->item(row)) {
                item->setData(Qt::DecorationRole, entry.thumb);
                if (!entry.size.isEmpty()) {
                    item->setToolTip(QStringLiteral("%1\n%2 × %3 px\n相机%4 · 第 %5 / %6 张")
                                         .arg(QFileInfo(entry.path).fileName())
                                         .arg(entry.size.width())
                                         .arg(entry.size.height())
                                         .arg(entry.camera + 1)
                                         .arg(row + 1)
                                         .arg(m_visible.size()));
                }
            }
        }
        ++i;
        if (budget.elapsed() >= 24)
            break;
    }
    m_thumbCursor = i;
    if (i < m_entries.size()) {
        scheduleThumbLoad();
    } else {
        m_thumbCursor = 0;   // 本轮全部加载完；下次新增会从 before 重置
        Q_UNUSED(loadedAny)
    }
}

void LocalImageBrowser::rebuildStrip()
{
    m_visible = visibleEntries(m_camera);

    m_syncing = true;
    m_strip->clear();
    for (int row = 0; row < m_visible.size(); ++row) {
        const Entry &entry = m_entries.at(m_visible.at(row));
        auto *item = new QListWidgetItem(m_strip);
        item->setData(Qt::DecorationRole, entry.thumb);
        item->setSizeHint(kStripItemSize);
        item->setToolTip(entry.thumbLoaded
                             ? QStringLiteral("%1\n%2 × %3 px\n相机%4 · 第 %5 / %6 张")
                                   .arg(QFileInfo(entry.path).fileName())
                                   .arg(entry.size.width())
                                   .arg(entry.size.height())
                                   .arg(entry.camera + 1)
                                   .arg(row + 1)
                                   .arg(m_visible.size())
                             : QStringLiteral("%1\n缩略图加载中…\n相机%2 · 第 %3 / %4 张")
                                   .arg(QFileInfo(entry.path).fileName())
                                   .arg(entry.camera + 1)
                                   .arg(row + 1)
                                   .arg(m_visible.size()));
    }
    const int row = rowOf(m_current);
    if (row >= 0 && row < m_strip->count())
        m_strip->setCurrentRow(row);
    m_syncing = false;

    updateEmptyState();
    emit countChanged(m_visible.size());
}

void LocalImageBrowser::syncUi()
{
    const int total = m_visible.size();
    const int row = rowOf(m_current);

    m_indexLabel->setText(QStringLiteral("相机%1 · 当前图像 %2/%3")
                              .arg(m_camera + 1)
                              .arg(row >= 0 ? row + 1 : 0)
                              .arg(total));

    const QString path = currentPath();
    m_indexLabel->setToolTip(path.isEmpty() ? QString()
                                            : QDir::toNativeSeparators(path));

    m_prevButton->setEnabled(row > 0);
    m_nextButton->setEnabled(row >= 0 && row < total - 1);
    m_clearButton->setEnabled(!m_entries.isEmpty());
}

// 缩略图条横向滚动范围 → 底部 PillScrollBar（total = max + page，page = 一屏宽）
void LocalImageBrowser::syncScrollIndicator()
{
    if (!m_scrollIndicator || !m_strip)
        return;
    const QScrollBar *sb = m_strip->horizontalScrollBar();
    if (!sb)
        return;
    m_scrollIndicator->setRange(sb->maximum() + sb->pageStep(), sb->pageStep());
    m_scrollIndicator->setPosition(sb->value());
}

void LocalImageBrowser::updateEmptyState()
{
    // 空列表时显示占位槽 + 提示，有图时显示真实缩略图条
    const bool empty = m_visible.isEmpty();
    m_strip->setVisible(!empty);
    if (m_backdrop)
        m_backdrop->setVisible(empty);
    if (m_hint)
        m_hint->setVisible(false);
}

// ---------------------------------------------------------------- 交互

void LocalImageBrowser::contextMenuEvent(QContextMenuEvent *event)
{
    showContextMenu(event->globalPos());
}

void LocalImageBrowser::showContextMenu(const QPoint &globalPos)
{
    QMenu menu(this);
    menu.addAction(QStringLiteral("导入图像…"), this, &LocalImageBrowser::importImages);
    menu.addAction(QStringLiteral("导入文件夹…"), this, &LocalImageBrowser::importFolder);
    menu.addSeparator();

    QAction *exportAction = menu.addAction(QStringLiteral("导出当前图像…"),
                                           this, &LocalImageBrowser::exportCurrent);
    exportAction->setEnabled(!currentPath().isEmpty());
    QAction *exportAllAction = menu.addAction(QStringLiteral("导出全部图像…"),
                                              this, &LocalImageBrowser::exportAll);
    exportAllAction->setEnabled(!m_entries.isEmpty());

    menu.addSeparator();
    QAction *removeAction = menu.addAction(QStringLiteral("从列表移除当前图像"),
                                           this, &LocalImageBrowser::removeCurrent);
    removeAction->setEnabled(!currentPath().isEmpty());
    QAction *clearAction = menu.addAction(QStringLiteral("清空列表"),
                                          this, &LocalImageBrowser::clearAll);
    clearAction->setEnabled(!m_entries.isEmpty());

    menu.exec(globalPos);
}

void LocalImageBrowser::keyPressEvent(QKeyEvent *event)
{
    switch (event->key()) {
    case Qt::Key_Left:
        goPrev();
        event->accept();
        return;
    case Qt::Key_Right:
        goNext();
        event->accept();
        return;
    default:
        break;
    }
    QWidget::keyPressEvent(event);
}

bool LocalImageBrowser::eventFilter(QObject *watched, QEvent *event)
{
    QWidget *viewport = m_strip ? m_strip->viewport() : nullptr;
    if (m_strip && (watched == m_strip || (viewport && watched == viewport))) {
        // hover 小按钮：左上「查看」/ 右上「删除」；同一条上还承接左右滑动切换
        if (event->type() == QEvent::MouseButtonPress) {
            auto *me = static_cast<QMouseEvent *>(event);
            if (me->button() == Qt::LeftButton) {
                m_pressPos = me->pos();
                m_pressRow = -1;
                m_swiping = false;
                if (QListWidgetItem *item = m_strip->itemAt(me->pos())) {
                    m_pressRow = m_strip->row(item);
                    const QRect r = m_strip->visualItemRect(item);
                    const QRect viewRect(r.left() + 3, r.top() + 3, 20, 20);
                    const QRect delRect(r.right() - 23, r.top() + 3, 20, 20);
                    if (delRect.contains(me->pos())) {
                        setCurrentIndex(m_visible.value(m_pressRow, 0));
                        removeCurrent();
                        return true;
                    }
                    if (viewRect.contains(me->pos())) {
                        setCurrentIndex(m_visible.value(m_pressRow, 0));
                        emit previewRequested();
                        return true;
                    }
                }
            }
        } else if (event->type() == QEvent::MouseMove) {
            auto *me = static_cast<QMouseEvent *>(event);
            if (me->buttons() & Qt::LeftButton) {
                const QPoint d = me->pos() - m_pressPos;
                // 横向拖过阈值且明显大于纵向 → 进入滑动切换状态
                if (!m_swiping && qAbs(d.x()) >= 30 && qAbs(d.x()) > qAbs(d.y())) {
                    m_swiping = true;
                    if (viewport)
                        viewport->setCursor(Qt::ClosedHandCursor);
                }
            }
        } else if (event->type() == QEvent::MouseButtonRelease) {
            if (m_swiping) {
                auto *me = static_cast<QMouseEvent *>(event);
                const int dx = me->pos().x() - m_pressPos.x();
                m_swiping = false;
                if (viewport)
                    viewport->setCursor(Qt::OpenHandCursor);
                if (qAbs(dx) >= 30)
                    swipeBy(dx < 0 ? 1 : -1);
                me->accept();
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->key() == Qt::Key_Left) {
                goPrev();
                return true;
            }
            if (key->key() == Qt::Key_Right) {
                goNext();
                return true;
            }
            if (key->key() == Qt::Key_Delete) {
                removeCurrent();
                return true;
            }
        } else if (event->type() == QEvent::Wheel) {
            auto *wheel = static_cast<QWheelEvent *>(event);
            const int dy = wheel->angleDelta().y();
            const int dx = wheel->angleDelta().x();
            // 竖直滚轮：向下滚 = 下一张，向上滚 = 上一张（与 ‹ › 按钮、←/→ 键一致）
            if (dy != 0) {
                if (m_wheelAcc != 0 && ((m_wheelAcc > 0) != (dy > 0)))
                    m_wheelAcc = 0;
                m_wheelAcc += dy;
                if (qAbs(m_wheelAcc) >= 120) {
                    m_wheelAcc = 0;
                    if (dy < 0)
                        goNext();
                    else
                        goPrev();
                }
                wheel->accept();
                return true;
            }
            // 横向滚轮（Shift+滚轮 / 触控板横滑）：保持原来的横向滚动
            if (dx != 0) {
                QScrollBar *sb = m_strip->horizontalScrollBar();
                if (sb) {
                    sb->setValue(sb->value() - dx);
                    wheel->accept();
                    return true;
                }
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

// 滑动切换：以按下那张为基准切到上/下一张（没有按下项时以当前张为基准）
void LocalImageBrowser::swipeBy(int direction)
{
    if (m_visible.isEmpty())
        return;
    int row = m_pressRow;
    if (row < 0 || row >= m_visible.size())
        row = rowOf(m_current);
    if (row < 0)
        row = 0;
    const int target = row + direction;
    if (target < 0 || target >= m_visible.size() || target == row)
        return;
    setCurrentIndex(m_visible.at(target));
}

void LocalImageBrowser::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls()) {
        for (const QUrl &url : event->mimeData()->urls()) {
            const QFileInfo info(url.toLocalFile());
            if (info.isDir() || isImageFile(info.absoluteFilePath())) {
                event->acceptProposedAction();
                return;
            }
        }
    }
    event->ignore();
}

void LocalImageBrowser::dropEvent(QDropEvent *event)
{
    QStringList paths;
    for (const QUrl &url : event->mimeData()->urls()) {
        const QString local = url.toLocalFile();
        if (!local.isEmpty())
            paths.append(local);
    }
    if (paths.isEmpty()) {
        event->ignore();
        return;
    }
    addPaths(paths);
    event->acceptProposedAction();
}
