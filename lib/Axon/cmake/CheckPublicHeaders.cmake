# CheckPublicHeaders.cmake —— Axon 公开头与分层守卫（阶段 2，随构建/测试运行）
#
# 用法（由 CMake 目标 AxonGuards 调用，脚本模式执行，不产生构建产物）：
#   cmake -DAXON_SOURCE_DIR="<lib/Axon 的绝对路径>" -P CheckPublicHeaders.cmake
#
# 检查项（任一命中即 FATAL_ERROR，退出码非 0）：
# 1. 公开头（include/Axon/*.h）中的 `#include <Qt...>` 只允许 QtCore（AGENTS.md §9 不变量 1）。
# 2. 公开头正文（**去掉注释后**）禁止出现网络/进程/线程/定时器/事件循环/文件/日志分类
#    与任何 STL 用法：QNetworkAccessManager、QProcess、QThread、QThreadPool、QTimer、
#    QEventLoop、QFile、QLoggingCategory、QStringLiteral、std::
#    （注释里提到这些名字不算违规，例如"不出现 XXX"的说明）。
# 3. 核心域（src/core/**）禁止 include 网络/文件/配置/进程相关头：
#    QtNetwork、QProcess、QFile、QDir、QSettings、QStandardPaths（01 分册 §5.5）。
# 4. 协议适配器（src/adapter/protocol/**）只允许 include 传输**端口**头
#    `src/adapter/net/IHttpTransport.h`；其余 adapter/net 头（含 QtNetworkTransport.h 与
#    未来新增的传输实现头）以及任何 QtNetwork 头一律违规。
#    端口/实现的区分（t54 裁决）：协议层只认识 `IHttpTransport`/`IHttpSink` 的**形状**，
#    不得依赖任何具体传输实现或 QtNetwork 类型；判定按 include 目标的**文件名**，
#    因此相对路径写法（`"../net/IHttpTransport.h"`）同样放行端口、拦住实现。
# 5. 公开头数量与名字必须是设计口径的 13 个（主文档 §3.1、01 分册 §3.1、裁决 C-8）：
#    新增/删除公开头必须同步文档与本脚本的期望清单。
#
# 设计依据：docs/design_zh.md §10.3、01 分册 §5.5、AGENTS.md §4。
#
# 实现注意：不用 file(STRINGS) 读取源码——它按"可打印 ASCII"切串，会把 UTF-8 中文注释
# 切碎并伪造行号。这里统一用 file(READ) + 转义分号 + 按换行拆列表（CMP0007 为 NEW，
# 空行保留，因此行号与真实文件一致）。

cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED AXON_SOURCE_DIR)
    message(FATAL_ERROR "[guards] 缺少参数 AXON_SOURCE_DIR（应指向 lib/Axon 目录）")
endif()

set(_axon_include_dir "${AXON_SOURCE_DIR}/include/Axon")
if(NOT IS_DIRECTORY "${_axon_include_dir}")
    message(FATAL_ERROR "[guards] 找不到公开头目录：${_axon_include_dir}")
endif()

# 读取文件并去掉 C 风格注释，输出"只剩代码"的行列表（行号与原文件一致）。
# 说明：公开头注释里会提到禁用符号（如"不出现 QProcess"），必须先剥离再判定。
function(axon_read_code_lines _file _out_var)
    file(READ "${_file}" _content)
    # 去掉 CR，统一按 LF 分行（同时避免 CRLF 文件行尾多出 \r）
    string(REPLACE "\r" "" _content "${_content}")
    # 分号先转义，避免 `};` 之类的分号把一行拆成多个列表元素
    string(REPLACE ";" "\\;" _content "${_content}")
    string(REPLACE "\n" ";" _lines "${_content}")

    set(_in_block FALSE)
    set(_clean_lines "")
    foreach(_line IN LISTS _lines)
        set(_code "")
        set(_rest "${_line}")
        while(TRUE)
            if(_in_block)
                # 块注释内：找结束标记，找不到就丢弃整行剩余内容
                string(FIND "${_rest}" "*/" _close)
                if(_close EQUAL -1)
                    set(_rest "")
                    break()
                endif()
                math(EXPR _after "${_close} + 2")
                string(SUBSTRING "${_rest}" ${_after} -1 _rest)
                set(_in_block FALSE)
            else()
                string(FIND "${_rest}" "/*" _open)
                if(_open EQUAL -1)
                    # 没有块注释开始：在行注释处截断
                    string(FIND "${_rest}" "//" _line_comment)
                    if(_line_comment EQUAL -1)
                        string(APPEND _code "${_rest}")
                    else()
                        string(SUBSTRING "${_rest}" 0 ${_line_comment} _head)
                        string(APPEND _code "${_head}")
                    endif()
                    break()
                else()
                    # 取块注释前的代码，再进入块注释状态继续找结束标记
                    string(SUBSTRING "${_rest}" 0 ${_open} _head)
                    string(APPEND _code "${_head}")
                    math(EXPR _after "${_open} + 2")
                    string(SUBSTRING "${_rest}" ${_after} -1 _rest)
                    set(_in_block TRUE)
                endif()
            endif()
        endwhile()
        list(APPEND _clean_lines "${_code}")
    endforeach()
    set(${_out_var} "${_clean_lines}" PARENT_SCOPE)
endfunction()

# 扫描一个文件里的 #include 目标是否命中禁用前缀（分层守卫用）
function(axon_check_forbidden_includes _file _forbidden_prefixes)
    axon_read_code_lines("${_file}" _code_lines)
    set(_line_no 0)
    foreach(_line IN LISTS _code_lines)
        math(EXPR _line_no "${_line_no} + 1")
        # 只认本行第一个 include，够用且不会把注释里的示例当成真实 include
        string(REGEX MATCH "#[ \t]*include[ \t]*[<\"][^>\"]*[>\"]" _inc "${_line}")
        if(NOT _inc STREQUAL "")
            string(REGEX REPLACE ".*[<\"]([^>\"]*)[>\"].*" "\\1" _target "${_inc}")
            foreach(_prefix IN LISTS _forbidden_prefixes)
                string(FIND "${_target}" "${_prefix}" _hit)
                if(NOT _hit EQUAL -1)
                    message(FATAL_ERROR
                        "[guards] 分层违规：${_file}:${_line_no} 包含了禁用头 ${_target}"
                        "（命中规则：${_prefix}）")
                endif()
            endforeach()
        endif()
    endforeach()
endfunction()

# ----------------------------------------------------------------------------
# 1 + 2：公开头只允许 QtCore；正文禁止网络/进程/线程/定时器/事件循环/文件/日志/STL
# ----------------------------------------------------------------------------
# 禁词表（去注释后扫描）：除网络与进程外，也拦住"能在公开头里引入 I/O、定时器、
# 事件循环或日志分类"的 QtCore 类型，以及任何 STL 使用（公开头只允许 Qt 值类型）。
set(_axon_forbidden_symbols
    "QNetworkAccessManager"
    "QProcess"
    "QThread"
    "QThreadPool"
    "QTimer"
    "QEventLoop"
    "QFile"
    "QLoggingCategory"
    "QStringLiteral"
    "std::")

file(GLOB _axon_public_headers "${_axon_include_dir}/*.h")
list(SORT _axon_public_headers)
if(NOT _axon_public_headers)
    message(FATAL_ERROR "[guards] 公开头目录为空：${_axon_include_dir}")
endif()

# 公开头数量与名字是设计口径的一部分（主文档 §3.1、01 分册 §3.1、裁决 C-8）：
# 多一个/少一个都视为违规，新增或删除头必须同步设计文档与本清单。
set(_axon_expected_headers
    Axon Client Config Error Export LlmProvider ProviderConfig
    Request Session Tool ToolPolicy Types Version)
list(SORT _axon_expected_headers)
list(LENGTH _axon_expected_headers _axon_expected_count)
set(_axon_actual_names "")
foreach(_header IN LISTS _axon_public_headers)
    get_filename_component(_header_name "${_header}" NAME_WE)
    list(APPEND _axon_actual_names "${_header_name}")
endforeach()
list(SORT _axon_actual_names)
list(LENGTH _axon_actual_names _axon_actual_count)
if(NOT _axon_actual_count EQUAL _axon_expected_count)
    message(FATAL_ERROR
        "[guards] 公开头数量为 ${_axon_actual_count}，设计口径为 ${_axon_expected_count} 个"
        "（主文档 §3.1）；新增/删除头必须同步文档与本守卫的期望清单")
endif()
if(NOT _axon_actual_names STREQUAL _axon_expected_headers)
    message(FATAL_ERROR
        "[guards] 公开头名字与设计口径不一致：\n"
        "  实际：${_axon_actual_names}\n"
        "  期望：${_axon_expected_headers}")
endif()

set(_axon_public_header_count 0)
foreach(_header IN LISTS _axon_public_headers)
    math(EXPR _axon_public_header_count "${_axon_public_header_count} + 1")
    axon_read_code_lines("${_header}" _code_lines)

    set(_line_no 0)
    foreach(_line IN LISTS _code_lines)
        math(EXPR _line_no "${_line_no} + 1")

        # 1) Qt include 白名单：只允许 QtCore
        string(REGEX MATCH "#[ \t]*include[ \t]*<([^>]*)>" _inc "${_line}")
        if(NOT _inc STREQUAL "")
            string(REGEX REPLACE ".*<([^>]*)>.*" "\\1" _target "${_inc}")
            string(FIND "${_target}" "Qt" _qt_prefix)
            if(_qt_prefix EQUAL 0)
                string(FIND "${_target}" "QtCore" _core_prefix)
                if(NOT _core_prefix EQUAL 0)
                    message(FATAL_ERROR
                        "[guards] 公开头越界：${_header}:${_line_no} include 了 ${_target}，"
                        "只允许 QtCore（AGENTS.md §9 不变量 1）")
                endif()
            endif()
        endif()

        # 2) 禁用符号
        foreach(_symbol IN LISTS _axon_forbidden_symbols)
            string(FIND "${_line}" "${_symbol}" _hit)
            if(NOT _hit EQUAL -1)
                message(FATAL_ERROR
                    "[guards] 公开头越界：${_header}:${_line_no} 出现禁用符号 ${_symbol}"
                    "（公开头不得暴露网络/进程/线程/定时器/事件循环/文件/日志类型与任何 STL 用法）")
            endif()
        endforeach()
    endforeach()
endforeach()

# ----------------------------------------------------------------------------
# 3：核心域零 I/O（禁网络/文件/配置/进程）
# ----------------------------------------------------------------------------
file(GLOB_RECURSE _axon_core_files
    "${AXON_SOURCE_DIR}/src/core/*.h"
    "${AXON_SOURCE_DIR}/src/core/*.cpp")
list(SORT _axon_core_files)
foreach(_file IN LISTS _axon_core_files)
    axon_check_forbidden_includes("${_file}"
        "QtNetwork/;QProcess;QFile;QDir;QSettings;QStandardPaths")
endforeach()

# ----------------------------------------------------------------------------
# 4：协议适配器只允许引用传输**端口**头（其余 adapter/net 头与 QtNetwork 一律违规）
#    - 允许：`net/IHttpTransport.h`（协议层唯一允许包含的传输头；相对路径也按文件名放行）
#    - 违规：`QtNetworkTransport.h`、adapter/net 下未来新增的传输实现头、任何 QtNetwork 头
#    判定用 include 目标的**文件名**而非目录字符串，避免"相对路径绕过目录前缀检查"。
# ----------------------------------------------------------------------------
set(_axon_transport_port_header "IHttpTransport.h")

# 扫描协议适配器文件：端口头放行，其余 net/ 路径与 QtNetwork 一律 FATAL_ERROR
function(axon_check_protocol_includes _file _port_header_name)
    axon_read_code_lines("${_file}" _code_lines)
    set(_line_no 0)
    foreach(_line IN LISTS _code_lines)
        math(EXPR _line_no "${_line_no} + 1")
        # 只认本行第一个 include（与 axon_check_forbidden_includes 同口径）
        string(REGEX MATCH "#[ \t]*include[ \t]*[<\"][^>\"]*[>\"]" _inc "${_line}")
        if(NOT _inc STREQUAL "")
            string(REGEX REPLACE ".*[<\"]([^>\"]*)[>\"].*" "\\1" _target "${_inc}")
            get_filename_component(_target_name "${_target}" NAME)
            # 端口头：协议层唯一允许的传输头，直接放行
            if(_target_name STREQUAL _port_header_name)
                continue()
            endif()
            # 传输实现头（含相对路径写法）与 QtNetwork：违规
            string(FIND "${_target}" "net/" _net_hit)
            string(FIND "${_target}" "QtNetwork" _qtnetwork_hit)
            if(NOT _net_hit EQUAL -1 OR NOT _qtnetwork_hit EQUAL -1)
                message(FATAL_ERROR
                    "[guards] 分层违规：${_file}:${_line_no} 包含了传输实现头 ${_target}"
                    "（协议层只允许端口头 net/${_port_header_name}；传输实现与 QtNetwork 一律不得引用）")
            endif()
        endif()
    endforeach()
endfunction()

file(GLOB_RECURSE _axon_protocol_files
    "${AXON_SOURCE_DIR}/src/adapter/protocol/*.h"
    "${AXON_SOURCE_DIR}/src/adapter/protocol/*.cpp")
list(SORT _axon_protocol_files)
foreach(_file IN LISTS _axon_protocol_files)
    axon_check_protocol_includes("${_file}" "${_axon_transport_port_header}")
endforeach()

# 汇总输出（成功路径）
list(LENGTH _axon_core_files _axon_core_count)
list(LENGTH _axon_protocol_files _axon_protocol_count)
message(STATUS "[guards] 通过：公开头 ${_axon_public_header_count} 个（仅 QtCore，数量与名字符合 13 头口径）；"
               "核心域 ${_axon_core_count} 个文件（零 I/O）；"
               "协议适配器 ${_axon_protocol_count} 个文件（只允许端口头 IHttpTransport.h）")
