// FileFormatFactory.h — 文件格式工厂与探测
//
// 内容优先: 读取文件头由各格式 probeScore 打分, 取最高分;
// 无匹配时按扩展名兜底; 仍失败返回 nullptr.
#ifndef FILE_FORMAT_FACTORY_H
#define FILE_FORMAT_FACTORY_H

#include "IFrameFile.h"
#include <QMap>
#include <QStringList>
#include <functional>

class FileFormatFactory {
public:
    using CreatorFn = std::function<IFrameFileFormat *()>;

    static FileFormatFactory &instance();

    void registerFormat(const QString &formatId, CreatorFn creator);

    IFrameFileFormat *createByFormatId(const QString &formatId) const;
    IFrameFileFormat *createByPath(const QString &path) const;

    // 读入口: 探测 → 选最高分 → 创建并打开 reader
    IFrameFileReader *openReader(const QString &path, QString *error) const;

    QStringList registeredFormats() const;

private:
    FileFormatFactory();

    QStringList m_formatIds;
    QMap<QString, CreatorFn> m_creators;
};

#endif // FILE_FORMAT_FACTORY_H
