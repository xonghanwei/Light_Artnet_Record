// FileFormatFactory.cpp
#include "FileFormatFactory.h"
#include "ArtNetFrameFormat.h"
#include "Dmx512FrameFormat.h"
#include "SacnFrameFormat.h"

#include <QFile>
#include <QFileInfo>

FileFormatFactory &FileFormatFactory::instance() {
    static FileFormatFactory inst;
    return inst;
}

FileFormatFactory::FileFormatFactory() {
    registerFormat(QStringLiteral("artnet"), []() { return new ArtNetFrameFormat; });
    registerFormat(QStringLiteral("dmx512"), []() { return new Dmx512FrameFormat; });
    registerFormat(QStringLiteral("sacn"),   []() { return new SacnFrameFormat; });
}

void FileFormatFactory::registerFormat(const QString &formatId, CreatorFn creator) {
    const QString id = formatId.toLower();
    if (!m_creators.contains(id)) m_formatIds.append(id);
    m_creators[id] = std::move(creator);
}

IFrameFileFormat *FileFormatFactory::createByFormatId(const QString &formatId) const {
    auto it = m_creators.constFind(formatId.toLower());
    if (it == m_creators.constEnd()) return nullptr;
    return it.value()();
}

IFrameFileFormat *FileFormatFactory::createByPath(const QString &path) const {
    const QString ext = QFileInfo(path).suffix().toLower();
    if (ext.isEmpty()) return nullptr;
    for (const QString &id : m_formatIds) {
        IFrameFileFormat *fmt = createByFormatId(id);
        if (!fmt) continue;
        if (fmt->fileExtensions().contains(ext)) return fmt;
        delete fmt;
    }
    return nullptr;
}

QStringList FileFormatFactory::registeredFormats() const {
    return m_formatIds;
}

IFrameFileReader *FileFormatFactory::openReader(const QString &path, QString *error) const {
    QFile probe(path);
    if (!probe.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("无法打开文件: %1").arg(path);
        return nullptr;
    }
    const QByteArray head = probe.read(64);
    probe.close();

    // 1) 内容探测: 取最高分
    IFrameFileFormat *selected = nullptr;
    int bestScore = 0;
    for (const QString &id : m_formatIds) {
        IFrameFileFormat *fmt = createByFormatId(id);
        if (!fmt) continue;
        const int score = fmt->probeScore(head);
        if (score > bestScore) {
            delete selected;
            selected = fmt;
            bestScore = score;
        } else {
            delete fmt;
        }
    }

    // 2) 扩展名兜底
    if (!selected)
        selected = createByPath(path);

    if (!selected) {
        if (error) *error = QStringLiteral("未知文件格式: %1").arg(path);
        return nullptr;
    }

    IFrameFileReader *reader = selected->createReader();
    QString formatError = selected->lastError();
    delete selected;

    if (!reader) {
        if (error) *error = formatError.isEmpty()
                                ? QStringLiteral("该格式不支持读取: %1").arg(path)
                                : formatError;
        return nullptr;
    }
    if (!reader->open(path)) {
        delete reader;
        if (error) *error = QStringLiteral("打开文件失败: %1").arg(path);
        return nullptr;
    }
    return reader;
}
