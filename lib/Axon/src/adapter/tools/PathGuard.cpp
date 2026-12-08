/**
 * @file   PathGuard.cpp
 * @brief  工作目录围栏的实现（路径规范化、前缀校验、写场景额外拒绝）。
 *
 * 设计依据：03 分册 §5.2、§8.3 的 T-07/T-08/T-09/T-10/T-35。
 *
 * 处理顺序（与 03 §5.2 的流程图逐条对应）：
 * 1. 围栏可用性（不可用 → ToolPathInvalid）；
 * 2. 入参判空 / 判 `NUL`（ToolPathInvalid）；
 * 3. 拼到围栏根（相对）或原样（绝对），再做词法折叠 `QDir::cleanPath`；
 * 4. 物理解析 `canonicalFilePath`，目标不存在时解析最近的已存在父目录并拼回剩余段；
 * 5. 前缀校验（Windows/macOS 大小写不敏感）；
 * 6. 写场景：拒绝符号链接目标、Windows ADS / 保留设备名 / 尾部空格与点。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "PathGuard.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QStringList>

#include <Axon/Error.h>

namespace axon {

namespace {

/**
 * @brief 统一路径形式：原生分隔符 → `/`，再做词法折叠（消掉 `.` 与 `..`）。
 * @param[in] path 原始路径
 * @return 折叠后的路径（保留绝对/相对语义）
 */
QString normalizedPath(const QString &path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path));
}

/**
 * @brief 判断 canonical 路径是否落在围栏根之内。
 *
 * 判定：`candidate == root` 或 `candidate` 以 `root + "/"` 开头；
 * Windows 与 macOS 的文件系统默认大小写不敏感，因此用 `Qt::CaseInsensitive`。
 *
 * @param[in] candidate 已 canonical 化的绝对路径（`/` 分隔）
 * @param[in] root      围栏根的 canonical 绝对路径（`/` 分隔）
 * @return true 在围栏内；false 越界
 */
bool pathWithinRoot(const QString &candidate, const QString &root)
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    const Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif

    // 围栏根本身也算"在围栏内"（写场景由上层判定"目标是目录"）
    if (0 == candidate.compare(root, sensitivity))
    {
        return true;
    }
    // 前缀校验必须带分隔符，避免 `/tmp/ab` 被误判为 `/tmp/a` 的子路径；
    // 根为文件系统根（`/` 或 `C:/`）时本身已带分隔符，直接用它作前缀
    const QString rootPrefix = root.endsWith(QChar('/')) ? root : (root + QString("/"));
    return candidate.startsWith(rootPrefix, sensitivity);
}

/**
 * @brief 物理解析：canonical 化一个可能尚不存在的路径。
 *
 * 逐级向上找到第一个"存在或本身是符号链接"的祖先，取其 canonical 路径，
 * 再把中间缺失的路径段（保持原顺序）拼回去。找不到任何已存在祖先时退回词法折叠结果，
 * 由调用方的前缀校验兜底（越界 → ToolPathOutsideWorkspace）。坏符号链接
 * （canonicalFilePath 为空）返回空串，调用方按 ToolPathInvalid 处理。
 *
 * @param[in] absoluteCleanedPath 已词法折叠的绝对路径（`/` 分隔）
 * @return canonical 路径；无法解析（坏链接）时为空串
 */
QString canonicalWithMissingTail(const QString &absoluteCleanedPath)
{
    QString current = absoluteCleanedPath;
    QString missingTail;

    while (true)
    {
        const QFileInfo info(current);
        if ((true == info.exists()) || (true == info.isSymLink()))
        {
            QString canonical = info.canonicalFilePath();
            if (true == canonical.isEmpty())
            {
                // 坏符号链接 / 无访问权限：不猜，交给调用方判为路径非法
                return QString();
            }
            canonical = normalizedPath(canonical);
            if (false == missingTail.isEmpty())
            {
                canonical = normalizedPath(canonical + QString("/") + missingTail);
            }
            return canonical;
        }

        const int slashIndex = current.lastIndexOf(QChar('/'));
        if (slashIndex <= 0)
        {
            // 已无更上层的已存在祖先（如 Windows 上不存在的盘符）：退回词法折叠结果
            return absoluteCleanedPath;
        }

        const QString segment = current.mid(slashIndex + 1);
        missingTail = missingTail.isEmpty() ? segment
                                            : (segment + QString("/") + missingTail);
        QString parent = current.left(slashIndex);
        if ((2 == parent.size()) && (QChar(':') == parent.at(1)))
        {
            // 盘符不能单独交给 QFileInfo：Windows 上 "C:" 表示"当前盘的工作目录"，
            // 直接解析会得到错误祖先；补回分隔符变成 "C:/"（盘根）再继续向上找
            parent += QString("/");
        }
        current = parent;
    }
}

#ifdef Q_OS_WIN
/**
 * @brief Windows 保留设备名清单（比较前统一大写，且只比较扩展名之前的部分）。
 * @return 保留名的静态列表
 */
const QStringList &reservedDeviceNames()
{
    static const QStringList kNames = QStringList()
        << QString("CON") << QString("PRN") << QString("AUX") << QString("NUL")
        << QString("COM1") << QString("COM2") << QString("COM3") << QString("COM4")
        << QString("COM5") << QString("COM6") << QString("COM7") << QString("COM8")
        << QString("COM9") << QString("LPT1") << QString("LPT2") << QString("LPT3")
        << QString("LPT4") << QString("LPT5") << QString("LPT6") << QString("LPT7")
        << QString("LPT8") << QString("LPT9");
    return kNames;
}
#endif

/**
 * @brief 写场景下拒绝 Windows 特有的危险路径段（03 分册 §5.2 第 6 条）。
 *
 * 命中即拒绝的三类：路径段含冒号（NTFS 备用数据流）、路径段以空格或点结尾
 * （Windows 会静默截断）、路径段是保留设备名（CON/NUL/COM1…）。
 * 非 Windows 平台该检查不生效（这些名字在 Unix 上合法）。
 *
 * @param[in] relativePath 相对围栏根的路径（不含盘符，避免把 `C:` 误判为 ADS）
 * @return true 命中危险路径段；false 安全
 */
bool hasUnsafeWindowsWriteSegment(const QString &relativePath)
{
#ifdef Q_OS_WIN
    const QStringList segments = relativePath.split(QChar('/'));
    for (const QString &segment : segments)
    {
        if (true == segment.isEmpty())
        {
            continue;
        }
        // NTFS 备用数据流：合法路径段里不允许出现冒号
        if (true == segment.contains(QChar(':')))
        {
            return true;
        }
        // Windows 会静默去掉路径段尾部的空格与点（可能造成"校验路径≠实际路径"）
        if ((true == segment.endsWith(QChar(' '))) || (true == segment.endsWith(QChar('.'))))
        {
            return true;
        }
        // 保留设备名：只比较扩展名之前的部分
        QString baseName = segment;
        const int dotIndex = baseName.indexOf(QChar('.'));
        if (dotIndex >= 0)
        {
            baseName = baseName.left(dotIndex);
        }
        const QString upperName = baseName.toUpper();
        if (true == reservedDeviceNames().contains(upperName))
        {
            return true;
        }
    }
#else
    Q_UNUSED(relativePath);
#endif
    return false;
}

/**
 * @brief 统一的失败收口：填 Error 并返回 false。
 * @param[out] error   错误出参，可为 nullptr
 * @param[in]  code    错误码
 * @param[in]  message 中文短句（不含绝对路径，避免进日志/模型时泄露）
 * @return 恒为 false（便于 `return failPath(...)` 写法）
 */
bool failPath(Error *error, ErrorCode code, const QString &message)
{
    if (nullptr != error)
    {
        *error = Error();
        error->code = code;
        error->message = message;
    }
    return false;
}

} // namespace

PathGuard::PathGuard(const QString &workspaceRoot)
    : m_usable(false)
{
    // 配置里的路径可能带首尾空白（手改 JSON 常见），先裁掉再判定
    const QString trimmedRoot = workspaceRoot.trimmed();
    if (true == trimmedRoot.isEmpty())
    {
        // 空串 = "未配置"：不是配置错误，但围栏不可用（fail-closed）
        return;
    }

    const QFileInfo rootInfo(normalizedPath(trimmedRoot));
    if (false == rootInfo.isAbsolute())
    {
        return;
    }
    if ((false == rootInfo.exists()) || (false == rootInfo.isDir()))
    {
        return;
    }

    const QString canonicalRoot = normalizedPath(rootInfo.canonicalFilePath());
    if (true == canonicalRoot.isEmpty())
    {
        return;
    }

    m_root = canonicalRoot;
    m_usable = true;
}

bool PathGuard::isUsable() const
{
    return m_usable;
}

QString PathGuard::rootPath() const
{
    return m_root;
}

bool PathGuard::resolve(const QString &inputPath, bool forWrite,
                        QString *canonicalPath, Error *error) const
{
    if (nullptr != canonicalPath)
    {
        canonicalPath->clear();
    }

    // 1) 围栏不可用：工具整体不可用，绝不退化为"任意路径放行"
    if (false == m_usable)
    {
        return failPath(error, ErrorCode::ToolPathInvalid,
                        QString("工作目录围栏未配置或不可用，文件与 Shell 工具默认关闭"));
    }
    if (nullptr == canonicalPath)
    {
        return failPath(error, ErrorCode::InvalidArgument, QString("路径输出参数为空"));
    }

    // 2) 入参判空 / 判 NUL（03 §5.2 第 1 条）
    if ((true == inputPath.isEmpty()) || (true == inputPath.contains(QChar(0))))
    {
        return failPath(error, ErrorCode::ToolPathInvalid, QString("路径为空或包含非法字符"));
    }

    // 3) 相对路径拼到围栏根之后；绝对路径原样保留，随后仍要过前缀校验
    const QString candidate = QDir::isAbsolutePath(inputPath)
                                  ? normalizedPath(inputPath)
                                  : normalizedPath(m_root + QString("/") + inputPath);
    if (true == candidate.isEmpty())
    {
        return failPath(error, ErrorCode::ToolPathInvalid, QString("路径无法规范化"));
    }

    // 4) 写场景：目标本身是符号链接 → 直接拒绝（T-10；canonical 之后可能落在围栏内，
    //    但"写穿符号链接"会改写链接指向的真实文件，属于不可接受的隐式重定向）
    if ((true == forWrite) && (true == QFileInfo(candidate).isSymLink()))
    {
        return failPath(error, ErrorCode::ToolPathInvalid,
                        QString("拒绝写入符号链接目标（请先删除链接或改用真实路径）"));
    }

    // 5) 物理解析：解开符号链接 / junction；目标不存在时解析最近的已存在父目录
    const QString canonical = canonicalWithMissingTail(candidate);
    if (true == canonical.isEmpty())
    {
        return failPath(error, ErrorCode::ToolPathInvalid,
                        QString("路径无法规范化（可能是损坏的符号链接）"));
    }

    // 6) 前缀校验：canonical 之后仍必须落在围栏内（T-09 符号链接逃逸在此被拦下）
    if (false == pathWithinRoot(canonical, m_root))
    {
        return failPath(error, ErrorCode::ToolPathOutsideWorkspace,
                        QString("路径越出工作目录围栏"));
    }

    // 7) 写场景：Windows 专有的危险路径段（ADS / 保留设备名 / 尾部空格与点）
    if (true == forWrite)
    {
        const QString relativePath = canonical.mid(m_root.size());
        if (true == hasUnsafeWindowsWriteSegment(relativePath))
        {
            return failPath(error, ErrorCode::ToolPathInvalid,
                            QString("路径包含 Windows 不允许的路径段（备用数据流/保留设备名/尾部空格或点）"));
        }
    }

    *canonicalPath = canonical;
    return true;
}

} // namespace axon
