#ifndef IMAGEBROWSER_H
#define IMAGEBROWSER_H

#include <QPixmap>
#include <QPoint>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QWidget>

class QLabel;
class QListWidget;
class QListWidgetItem;
class QToolButton;
class StripNavButton;
class PillScrollBar;

// 本地图像浏览条：
//   [本地图像] [‹ 上一张] [下一张 ›] 当前索引 0/0 文件名 … [导入][导出][清空]
//   —— 下方为缩略图条，支持点击切换、滚轮横向滚动、拖拽导入
class LocalImageBrowser : public QWidget
{
    Q_OBJECT

public:
    explicit LocalImageBrowser(QWidget *parent = nullptr);

    int count() const { return m_entries.size(); }                 // 两台相机合计
    int countOfCamera(int camera) const;                          // 指定相机的图像数
    QStringList pathsOfCamera(int camera) const;                   // 指定相机的图像路径（导入顺序）
    int camera() const { return m_camera; }                        // 当前相机（0/1）
    int currentIndex() const { return m_current; }
    bool isEmpty() const;                                          // 当前相机是否为空
    bool allEmpty() const { return m_entries.isEmpty(); }
    QString currentPath() const;
    QPixmap currentPixmap() const;

    static QStringList imageFilters();
    static bool isImageFile(const QString &path);
    // 扫描目录得到按序帧列表（在线/离线共用规则）：
    //   平铺目录：全部图片自然排序；嵌套目录：仅保留图片数==framesPerStitch 的子文件夹，
    //   按「子文件夹顺序 → 子文件夹内文件名」展平；validGroups/skippedGroups/skippedNames 返回统计。
    static QStringList scanSourceFrames(const QString &rootDir, int framesPerStitch,
                                        int *validGroups = nullptr, int *skippedGroups = nullptr,
                                        QStringList *skippedNames = nullptr);

public slots:
    void importImages();                   // 弹窗多选导入
    void importFolder();                   // 弹窗导入整个目录
    void addPaths(const QStringList &paths); // 文件/目录混合，自动过滤排序
    void exportCurrent();                  // 当前图另存为
    void exportAll();                      // 全部导出到目录
    void removeCurrent();
    void clearAll();
    void goPrev();
    void goNext();
    void setCurrentIndex(int index);
    // 设计稿：不同相机下需单独导入对应图像 —— 切换相机后本列表只展示该相机的图像
    void setCamera(int camera);

signals:
    void currentChanged(const QPixmap &pixmap, const QString &path);
    void countChanged(int count);
    void notify(const QString &message, const QString &level);
    // 缩略图 hover 上的「查看」：请主界面把当前图按 1:1 放到画布上
    void previewRequested();

protected:
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Entry {
        QString path;
        QPixmap thumb;
        QSize size;
        int camera = 0;   // 0=相机1，1=相机2
        bool thumbLoaded = false;   // 缩略图/尺寸是否已异步加载（大批量导入不阻塞界面）
    };

    QWidget *buildToolbar(QWidget *parent);
    void appendPath(const QString &path);
    void rebuildStrip();
    void scheduleThumbLoad();     // 预约下一批缩略图加载（事件循环空闲时执行）
    void loadThumbBatch();        // 分批加载缩略图：每批约 24ms，避免大批量导入卡死界面
    void syncUi();
    void publishCurrent();
    void showContextMenu(const QPoint &globalPos);
    void updateEmptyState();
    void syncScrollIndicator();   // 缩略图条滚动范围 → 底部 PillScrollBar
    // 缩略图条左右滑动：在按下那张的基础上切到上/下一张
    void swipeBy(int direction);
    QVector<int> visibleEntries(int camera) const;   // 该相机在 m_entries 中的下标
    int rowOf(int entryIndex) const;                 // entry 下标 → 当前缩略图条行号

    QVector<Entry> m_entries;
    int m_camera = 0;
    QVector<int> m_visible;      // 当前相机可见的 m_entries 下标
    QListWidget *m_strip = nullptr;
    QWidget *m_backdrop = nullptr;
    PillScrollBar *m_scrollIndicator = nullptr;   // 缩略图条下方 pill 滑动条
    QLabel *m_hint = nullptr;
    QLabel *m_indexLabel = nullptr;
    StripNavButton *m_prevButton = nullptr;   // 设计稿 18:8009：74×28 自绘「上一张 / 下一张」按钮
    StripNavButton *m_nextButton = nullptr;
    QToolButton *m_addButton = nullptr;
    QToolButton *m_folderButton = nullptr;
    QToolButton *m_clearButton = nullptr;

    int m_current = -1;
    QString m_lastDir;
    bool m_syncing = false;
    int  m_thumbCursor = 0;       // 缩略图异步加载游标（m_entries 下标）
    bool m_thumbScheduled = false; // 是否已预约下一批加载
    // 滑动切换手势状态
    QPoint m_pressPos;
    int m_pressRow = -1;
    bool m_swiping = false;
    // 滚轮切换累计量（够一格 120 才切一张）
    int m_wheelAcc = 0;
};

#endif // IMAGEBROWSER_H
