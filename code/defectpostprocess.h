#ifndef DEFECTPOSTPROCESS_H
#define DEFECTPOSTPROCESS_H

#include <QVector>
#include <QString>
#include <QStringList>
#include <algorithm>

#include "defectnames.h"
#include "vmtypes.h"

/**
 * @brief 缺陷框后处理（2.0 优化 T1）
 *
 * 命题要求：同一位置同时检出多种缺陷类型时，按
 *   破片 > 焊带缺失 > 焊带滑移 > 焊带偏移
 * 由高到低排序，仅输出优先级最高的缺陷类型。
 * 同时把同类别的重叠重复框合并（保留置信度更高者）。
 *
 * 判定「同一位置」：两框 IoU ≥ 0.30，或小框面积 60% 以上落在另一框内。
 */

// 缺陷优先级数值（越大越优先；非四类/异物记 0）
inline int defectPriority(const QString &name)
{
    const QString c = canonicalDefectName(name);
    if (c == QStringLiteral("破片"))
        return 4;
    if (c == QStringLiteral("焊带缺失"))
        return 3;
    if (c == QStringLiteral("焊带滑移"))
        return 2;
    if (c == QStringLiteral("焊带偏移"))
        return 1;
    return 0;
}

inline double boxArea(const BoxData &b)
{
    return (b.width > 0.0 && b.height > 0.0) ? b.width * b.height : 0.0;
}

// 两个轴对齐框（取中心+宽高）是否位置重叠到需要合并的程度
inline bool defectBoxesOverlap(const BoxData &a, const BoxData &b)
{
    if (a.width <= 0.0 || a.height <= 0.0 || b.width <= 0.0 || b.height <= 0.0)
        return false;
    const double ax1 = a.centerX - a.width / 2.0, ax2 = a.centerX + a.width / 2.0;
    const double ay1 = a.centerY - a.height / 2.0, ay2 = a.centerY + a.height / 2.0;
    const double bx1 = b.centerX - b.width / 2.0, bx2 = b.centerX + b.width / 2.0;
    const double by1 = b.centerY - b.height / 2.0, by2 = b.centerY + b.height / 2.0;
    const double iw = qMin(ax2, bx2) - qMax(ax1, bx1);
    const double ih = qMin(ay2, by2) - qMax(ay1, by1);
    if (iw <= 0.0 || ih <= 0.0)
        return false;
    const double inter = iw * ih;
    const double areaA = boxArea(a);
    const double areaB = boxArea(b);
    const double uni = areaA + areaB - inter;
    if (uni <= 0.0)
        return false;
    const double iou = inter / uni;
    const double contain = inter / qMin(areaA, areaB);   // 小框被大框覆盖比例
    return iou >= 0.30 || contain >= 0.60;
}

/**
 * @brief 按优先级去重：返回保留的缺陷框（顺序 = 优先级降序，同级置信度降序）
 */
inline QVector<DetectionBox> mergeDefectsByPriority(const QVector<DetectionBox> &input)
{
    QVector<DetectionBox> sorted = input;
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const DetectionBox &a, const DetectionBox &b) {
                         const int pa = defectPriority(a.labelName);
                         const int pb = defectPriority(b.labelName);
                         if (pa != pb)
                             return pa > pb;
                         return a.confidence > b.confidence;
                     });

    QVector<DetectionBox> kept;
    kept.reserve(sorted.size());
    for (const DetectionBox &d : sorted) {
        bool overlapped = false;
        for (const DetectionBox &k : kept) {
            if (defectBoxesOverlap(d.box, k.box)) {
                overlapped = true;
                break;
            }
        }
        if (!overlapped)
            kept.append(d);
    }
    return kept;
}

// 缺陷类别去重并按优先级排序（通讯回包用）
inline QStringList sortedUniqueDefectClasses(const QVector<DetectionBox> &list)
{
    QStringList classes;
    for (const DetectionBox &d : list) {
        const QString name = canonicalDefectName(d.labelName);
        if (!classes.contains(name))
            classes << name;
    }
    std::stable_sort(classes.begin(), classes.end(),
                     [](const QString &a, const QString &b) {
                         return defectPriority(a) > defectPriority(b);
                     });
    return classes;
}

#endif // DEFECTPOSTPROCESS_H
