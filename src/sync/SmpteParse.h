// SmpteParse.h — SMPTE 字符串解析 (多个时间码源共用)
#ifndef SYNC_SMPTE_PARSE_H
#define SYNC_SMPTE_PARSE_H

#include <QString>
#include <QStringList>

namespace syncutil {

/**
 * @brief 解析 "HH:MM:SS:FF" / "HH:MM:SS;FF" 为总帧数
 * @param tc  时间码文本 (首尾空白忽略)
 * @param fps 帧率 (>0)
 * @param frames 输出总帧数
 * @return 解析成功且字段合法返回 true
 */
inline bool parseSmpteFrames(const QString &tc, int fps, qint64 &frames) {
    const QString t = tc.trimmed();
    if (t.isEmpty() || fps <= 0) return false;
    const QChar sep = t.contains(QLatin1Char(';')) ? QLatin1Char(';') : QLatin1Char(':');
    const QStringList parts = t.split(sep);
    if (parts.size() != 4) return false;

    bool okH = false, okM = false, okS = false, okF = false;
    const int h = parts.at(0).toInt(&okH);
    const int m = parts.at(1).toInt(&okM);
    const int s = parts.at(2).toInt(&okS);
    const int f = parts.at(3).toInt(&okF);
    if (!(okH && okM && okS && okF) || h < 0 || m < 0 || s < 0 || f < 0)
        return false;

    frames = ((qint64(h) * 60 + m) * 60 + s) * fps + f;
    return true;
}

} // namespace syncutil

#endif // SYNC_SMPTE_PARSE_H
