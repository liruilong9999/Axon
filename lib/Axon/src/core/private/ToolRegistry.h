/**
 * @file   ToolRegistry.h
 * @brief  工具注册表（私有组件，header-only）：注册/注销/启停/查找/可用列表/忙标记。
 *
 * 设计依据：03 分册 §3.1.3（工具对象寿命）、§3.4（注册、发现与注销）、§4.1～§4.3（启用/禁用、
 *           "当前可用"定义）、§8.3 的 T-02/T-03/T-30；主文档 §5.2；04 分册 §6.1。
 *
 * 语义（与 03 分册逐条对齐）：
 * - **不拥有 `Tool` 对象**（R-14）：注册表只存裸指针；工具对象必须在 `unregisterTool()` 之后
 *   才可销毁，销毁前应确认 `isToolBusy(name)==false`（T-30）。注销**不等待**在途调用，
 *   库不会延长工具对象寿命；
 * - 注册即"默认关闭"：`Entry::enabled` 初始为 false，需宿主/Client 按配置显式开启
 *   （内置工具默认全关，03 §2.3）；
 * - **"当前可用"** = 已注册 ∧ 已启用 ∧ 未被 `tools.disabled` 排除 ∧
 *   `policy.allowedTools` 为空或包含该工具名（03 §4.2）；`availableTools()` 与请求组装同一口径；
 * - 重名、非法名、空 Schema 一律拒绝（03 §3.5 第 5/6 条）：重名 → `ToolAlreadyRegistered`，
 *   名字不符合 `[A-Za-z0-9_-]{1,128}` 或使用保留前缀 `axon.` → `ToolInvalidName`；
 * - 线程：只在 **Client 线程**读写（R-7）；本类不加锁，跨线程调用属于使用方误用。
 *
 * 本文件是私有头（`src/core/private/`），不进安装包、不被公开头包含（R-13 的 `_p.h` 惯例）。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_CORE_PRIVATE_TOOLREGISTRY_H
#define AXON_CORE_PRIVATE_TOOLREGISTRY_H

#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QRegularExpression>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QtGlobal>

#include <Axon/Error.h>
#include <Axon/Tool.h>
#include <Axon/Types.h>

namespace axon {

/**
 * @brief 工具注册表：工具的唯一真相来源（Client 私有实现持有，不导出）。
 *
 * 用法（Client 侧）：
 * @code
 * ToolRegistry registry;
 * registry.setFilters(config.tools.disabled, config.policy.allowedTools);
 * registry.registerTool(new OsInfoTool(config.tools.osInfo), &error);
 * registry.setToolEnabled(QString("os_info"), config.tools.osInfo.enabled);
 * @endcode
 */
class ToolRegistry
{
public:
    /// 构造空注册表
    ToolRegistry() = default;

    /// 析构：**不删除**任何 Tool（所有权归宿主，R-14）
    ~ToolRegistry() = default;

    Q_DISABLE_COPY(ToolRegistry)

    /**
     * @brief 注册一个工具。
     *
     * 校验顺序：空指针 → 名字合法（`[A-Za-z0-9_-]{1,128}`、非 `axon.` 前缀）→ 未重名 →
     * 参数 Schema 非空对象。通过后以"已注册但未启用"入库。
     *
     * @param[in]  pTool 工具对象（库不接管所有权，必须活过注销与在途调用）
     * @param[out] error 失败原因（`InvalidArgument` / `ToolInvalidName` / `ToolAlreadyRegistered`），
     *                   可为 nullptr；成功时清空为 `NoError`
     * @return true 注册成功；false 拒绝
     * @note 内置工具与自定义工具同一条路径；不允许同名覆盖（R-15）。
     */
    bool registerTool(Tool *pTool, Error *error = nullptr)
    {
        clearError(error);
        if (nullptr == pTool)
        {
            fillError(error, ErrorCode::InvalidArgument, QString("工具对象为空"));
            return false;
        }

        const QString toolName = pTool->name();
        if (false == isValidToolName(toolName))
        {
            fillError(error, ErrorCode::ToolInvalidName,
                      QString("工具名非法：只允许 [A-Za-z0-9_-]{1,128}，且不得使用保留前缀 axon."));
            return false;
        }
        if (true == m_entries.contains(toolName))
        {
            fillError(error, ErrorCode::ToolAlreadyRegistered,
                      QString("工具已注册（不允许同名覆盖）：%1").arg(toolName));
            return false;
        }

        // 无参工具也必须返回 {"type":"object","properties":{}}，空对象是端口契约违例（03 §3.5 第 5 条）
        if (true == pTool->parametersSchema().isEmpty())
        {
            fillError(error, ErrorCode::InvalidArgument,
                      QString("工具的 parametersSchema() 不能返回空对象（无参工具也要给 properties）"));
            return false;
        }

        Entry entry;
        entry.pTool = pTool;
        entry.enabled = false;  // 默认关闭：宿主必须显式开启（03 §2.3）
        entry.busyCount = 0;
        m_entries.insert(toolName, entry);
        return true;
    }

    /**
     * @brief 注销一个工具（内置工具也允许注销）。
     * @param[in]  name  工具名
     * @param[out] error 未注册时填 `ToolNotFound`，可为 nullptr
     * @return true 已移除；false 未注册
     * @note 不等待在途调用；注销后 `isToolBusy()` 按"未注册"返回 false（03 §3.4/T-30）。
     */
    bool unregisterTool(const QString &name, Error *error = nullptr)
    {
        clearError(error);
        if (false == m_entries.contains(name))
        {
            fillError(error, ErrorCode::ToolNotFound, QString("工具未注册：%1").arg(name));
            return false;
        }
        m_entries.remove(name);
        return true;
    }

    /**
     * @brief 是否已注册（不区分启用/禁用）。
     * @param[in] name 工具名
     * @return true 已注册
     */
    bool contains(const QString &name) const
    {
        return m_entries.contains(name);
    }

    /**
     * @brief 按名字查找已注册工具（不区分启用/禁用）。
     * @param[in] name 工具名
     * @return 工具指针；未注册时为 nullptr
     */
    Tool *findTool(const QString &name) const
    {
        const QMap<QString, Entry>::const_iterator iter = m_entries.constFind(name);
        if (m_entries.constEnd() == iter)
        {
            return nullptr;
        }
        return iter.value().pTool;
    }

    /**
     * @brief 按名字查找"当前可用"的工具（已注册 ∧ 已启用 ∧ 未被配置过滤）。
     * @param[in] name 工具名
     * @return 工具指针；不可用时为 nullptr（调用方据此回填 ToolNotFound / ToolDisabled）
     */
    Tool *findAvailableTool(const QString &name) const
    {
        const QMap<QString, Entry>::const_iterator iter = m_entries.constFind(name);
        if (m_entries.constEnd() == iter)
        {
            return nullptr;
        }
        if (false == isEntryAvailable(iter.key(), iter.value()))
        {
            return nullptr;
        }
        return iter.value().pTool;
    }

    /**
     * @brief 运行时启停一个已注册工具。
     * @param[in] name    工具名
     * @param[in] enabled 是否启用
     * @return true 已更新；false 未注册（不隐式注册）
     * @note 生效点：下一次请求组装（不进 tools 字段）与下一次执行前校验（03 §4.2）。
     */
    bool setToolEnabled(const QString &name, bool enabled)
    {
        QMap<QString, Entry>::iterator iter = m_entries.find(name);
        if (m_entries.end() == iter)
        {
            return false;
        }
        iter.value().enabled = enabled;
        return true;
    }

    /**
     * @brief 查询工具的启用位（不看配置过滤与注册状态）。
     * @param[in] name 工具名
     * @return true 已注册且已启用；未注册时为 false
     */
    bool isToolEnabled(const QString &name) const
    {
        const QMap<QString, Entry>::const_iterator iter = m_entries.constFind(name);
        if (m_entries.constEnd() == iter)
        {
            return false;
        }
        return iter.value().enabled;
    }

    /**
     * @brief 设置两个配置过滤器（`tools.disabled` 与 `policy.allowedTools`）。
     * @param[in] disabledNames 工具名黑名单（优先级最高，对内置与自定义工具都生效）
     * @param[in] allowedTools  白名单（非空时仅这些工具可用；为空表示不按白名单过滤）
     * @note 只保存副本；可在配置注入时调用一次，之后只读。
     */
    void setFilters(const QStringList &disabledNames, const QStringList &allowedTools)
    {
        m_disabled = disabledNames;
        m_allowedTools = allowedTools;
    }

    /**
     * @brief 当前可用工具的"中立描述"快照（供请求组装与 `Client::availableTools()`）。
     * @return `ToolSpec` 列表（按工具名升序，保证可复现）；无可用工具时为空列表
     * @note 与请求 `tools` 字段同一口径：已注册 ∧ 已启用 ∧ 未被过滤（03 §4.2）。
     */
    QList<ToolSpec> availableTools() const
    {
        QList<ToolSpec> specifications;
        QMap<QString, Entry>::const_iterator iter = m_entries.constBegin();
        for (; m_entries.constEnd() != iter; ++iter)
        {
            if (false == isEntryAvailable(iter.key(), iter.value()))
            {
                continue;
            }
            ToolSpec spec;
            spec.name = iter.key();
            spec.description = iter.value().pTool->description();
            spec.parameters = iter.value().pTool->parametersSchema();
            specifications.append(spec);
        }
        return specifications;
    }

    /**
     * @brief 工具是否有在途调用。
     * @param[in] name 工具名
     * @return true 有在途调用；未注册时为 false（03 §3.4：注销后按未注册处理）
     */
    bool isToolBusy(const QString &name) const
    {
        const QMap<QString, Entry>::const_iterator iter = m_entries.constFind(name);
        if (m_entries.constEnd() == iter)
        {
            return false;
        }
        return (iter.value().busyCount > 0);
    }

    /**
     * @brief 标记一次调用开始（`Client::isToolBusy` 的数据来源）。
     * @param[in] name 工具名；未注册时忽略（注销后迟到的开始标记不得崩溃）
     */
    void markCallStarted(const QString &name)
    {
        QMap<QString, Entry>::iterator iter = m_entries.find(name);
        if (m_entries.end() == iter)
        {
            return;
        }
        ++iter.value().busyCount;
    }

    /**
     * @brief 标记一次调用结束（与 `markCallStarted` 配对）。
     * @param[in] name 工具名；未注册时忽略；计数不会降到 0 以下
     */
    void markCallFinished(const QString &name)
    {
        QMap<QString, Entry>::iterator iter = m_entries.find(name);
        if (m_entries.end() == iter)
        {
            return;
        }
        if (iter.value().busyCount > 0)
        {
            --iter.value().busyCount;
        }
    }

    /**
     * @brief 清空注册表（Client 析构/重建装配时使用）。
     * @note 只清指针，**不删除** Tool（所有权归宿主，R-14）。
     */
    void clear()
    {
        m_entries.clear();
    }

    /**
     * @brief 校验工具名格式（03 §3.5 第 6 条）。
     * @param[in] name 工具名
     * @return true 合法（`[A-Za-z0-9_-]{1,128}` 且不以保留前缀 `axon.` 开头）
     */
    static bool isValidToolName(const QString &name)
    {
        static const QRegularExpression kNamePattern(QString("^[A-Za-z0-9_-]{1,128}$"));
        if (false == kNamePattern.match(name).hasMatch())
        {
            return false;
        }
        return false == name.startsWith(QString("axon."));
    }

private:
    /**
     * @brief 一个注册项。
     */
    struct Entry
    {
        Tool *pTool = nullptr;  ///< 工具对象（非拥有；宿主保证寿命）
        bool enabled = false;   ///< 启用位；注册时为 false（默认全关）
        int busyCount = 0;      ///< 在途调用计数（`isToolBusy` 的数据来源）
    };

    /**
     * @brief "当前可用"判定（注册表内部唯一口径）。
     * @param[in] name  工具名（已注册）
     * @param[in] entry 注册项
     * @return true 已启用且未被 `tools.disabled` / `policy.allowedTools` 过滤
     */
    bool isEntryAvailable(const QString &name, const Entry &entry) const
    {
        if (false == entry.enabled)
        {
            return false;
        }
        if (true == m_disabled.contains(name))
        {
            return false;
        }
        if ((false == m_allowedTools.isEmpty()) && (false == m_allowedTools.contains(name)))
        {
            return false;
        }
        return true;
    }

    /**
     * @brief 清空错误出参（成功路径统一调用，避免残留旧错误）。
     * @param[out] error 错误出参，可为 nullptr
     */
    static void clearError(Error *error)
    {
        if (nullptr != error)
        {
            *error = Error();
        }
    }

    /**
     * @brief 填错误出参。
     * @param[out] error   错误出参，可为 nullptr
     * @param[in]  code    错误码
     * @param[in]  message 中文短句
     */
    static void fillError(Error *error, ErrorCode code, const QString &message)
    {
        if (nullptr == error)
        {
            return;
        }
        *error = Error();
        error->code = code;
        error->message = message;
    }

    QMap<QString, Entry> m_entries;  ///< 工具名 → 注册项（QMap 保证 availableTools 顺序稳定）
    QStringList m_disabled;          ///< `tools.disabled` 黑名单副本
    QStringList m_allowedTools;      ///< `policy.allowedTools` 白名单副本（空 = 不过滤）
};

} // namespace axon

#endif // AXON_CORE_PRIVATE_TOOLREGISTRY_H
