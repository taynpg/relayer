# 给可执行文件挂 Windows 资源（图标 + 版本信息）。
#
# 三个 exe 的 VERSIONINFO 块一模一样，只有图标、描述、原始文件名不同。
# 复制三份 .rc 的代价是"改版本号要改三处"——而版本号的单一来源是
# 根 CMakeLists.txt 的 project(VERSION)，所以模板只留一份，用
# configure_file() 展开三次。
#
# 只在 WIN32 下生效：其他平台没有资源这个概念，凭空加一个 RC 语言
# 只会让 configure 失败。

function(relayer_embed_exe_info target icon description)
    if(NOT WIN32)
        return()
    endif()

    get_filename_component(ico "${icon}" ABSOLUTE)

    # RC 字符串里的反斜杠是转义符：路径必须换成正斜杠，否则
    # "D:\Git\..." 里的 \G 会被预处理器吃掉（"D:Git..."，报找不到文件）。
    file(TO_CMAKE_PATH "${ico}" ico)

    # FILEVERSION 是四段十进制数，project(VERSION) 是点分字符串。
    # 版本号可能少于三段（"2.0"），缺的补 0 而不是让 list(GET) 报错。
    string(REPLACE "." ";" parts "${PROJECT_VERSION}")
    foreach(i 0 1 2)
        list(LENGTH parts len)
        if(len LESS 3)
            list(APPEND parts 0)
        endif()
    endforeach()
    list(GET parts 0 ver_major)
    list(GET parts 1 ver_minor)
    list(GET parts 2 ver_patch)
    set(RELAYER_VER_COMMA "${ver_major},${ver_minor},${ver_patch},0")

    set(RELAYER_RC_ICON "${ico}")
    set(RELAYER_RC_DESC "${description}")
    set(RELAYER_RC_NAME "${target}")
    set(RELAYER_RC_VERSION "${PROJECT_VERSION}")

    set(rc_file "${CMAKE_CURRENT_BINARY_DIR}/${target}-exeinfo.rc")
    configure_file("${PROJECT_SOURCE_DIR}/cmake/exe_info.rc.in" "${rc_file}" @ONLY)

    # 生成物放构建目录：源码树里不落中间产物（见顶层 CMakeLists 的同一条约定）。
    target_sources(${target} PRIVATE "${rc_file}")
endfunction()
