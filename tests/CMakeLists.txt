# 测试。
#
# 命名规则：<模块>_test，一个可执行文件对应一个模块的单元测试。
# 目录按模块分，跟源码树一一对应：common/ filestore/ core/ ...
# 集成测试（需要起进程/端口）单独放 integration/，标签设为 [integration]，
# 默认不在 CI 的快速通道里跑。

# 测试目标专用的告警集。
#
# 与产品代码的唯一区别：clang 下关掉 -Wc2y-extensions。Catch2 的 TEST_CASE
# 用 __COUNTER__ 拼唯一名，而 clang 认为 __COUNTER__ 属于 C2y 扩展，在
# -Wpedantic（-Werror）下直接报错；GCC 没有这个告警类别，所以以前没暴露。
# 关的范围只限测试目标：产品代码里不该出现 C2y 特性，那边的告警保持全开。
function(relayer_set_test_warnings target)
    relayer_set_warnings(${target})
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MSVC)
        # check 过再关，避免旧 clang 不认这个选项时反倒留一堆提示。
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag("-Wno-c2y-extensions" RELAYER_HAS_NO_C2Y_EXTENSIONS)
        if(RELAYER_HAS_NO_C2Y_EXTENSIONS)
            target_compile_options(${target} PRIVATE -Wno-c2y-extensions)
        endif()
    endif()
endfunction()

add_executable(common_test
    common/Sha256Test.cpp
    common/CryptoTest.cpp
    common/DeflateTest.cpp
)
target_link_libraries(common_test PRIVATE relayer_common Catch2::Catch2WithMain)
target_include_directories(common_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
relayer_set_test_warnings(common_test)
add_test(NAME common COMMAND common_test)

add_executable(filestore_test
    filestore/StdFileStoreTest.cpp
    filestore/PathPolicyTest.cpp
    filestore/MemFileStoreTest.cpp
    filestore/XzCodecTest.cpp
    filestore/TarCodecTest.cpp
    filestore/ArchiveTest.cpp
)
target_link_libraries(filestore_test PRIVATE relayer_filestore Catch2::Catch2WithMain)
target_include_directories(filestore_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
relayer_set_test_warnings(filestore_test)
add_test(NAME filestore COMMAND filestore_test)

add_executable(core_test
    core/FrameTest.cpp
    core/ControlLinkTest.cpp
    core/TransferLinkTest.cpp
    core/PairingTest.cpp
    core/PayloadCipherTest.cpp
    core/AuthTest.cpp
    core/StateMachineTest.cpp
    core/MerkleTreeTest.cpp
    core/TransferPayloadTest.cpp
    core/WorkerPoolTest.cpp
    core/SendWindowTest.cpp
    core/TransferSenderTest.cpp
    core/TransferReceiverTest.cpp
    core/TransferPeerTest.cpp
    core/FrameReaderTest.cpp
    core/ConnectionTest.cpp
    core/HeartbeatTest.cpp
    core/SessionPolicyTest.cpp
    core/SessionTest.cpp
    core/PeerTableTest.cpp
    core/DataChannelTest.cpp
    core/FileListTest.cpp
    core/FileOpTest.cpp
    core/PathTextTest.cpp
)
# relayer_asio 是 relayer_core 的 PRIVATE 依赖（本模块内部用），所以测试
# 需要自己显式链接——ConnectionTest 直接 include <asio/...> 并用 io_context。
# relayer_platform 提供 ws2_32 / mswsock 等 socket 库。
target_link_libraries(core_test PRIVATE relayer_core relayer_asio relayer_platform Catch2::Catch2WithMain)
target_include_directories(core_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
relayer_set_test_warnings(core_test)
add_test(NAME core COMMAND core_test)

# 集成测试（需要真实 socket、耗时较长）单独登记，可以用 -L integration 选跑。
set_tests_properties(core PROPERTIES LABELS "unit")

# 文档与代码的一致性检查。
#
# 这类"文档声称是权威、代码是另一份真相"的东西，靠人盯必然漂移。
# 把它变成 CTest 里的断言，忘了同步就会红。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    # 架构约束：把 docs/DESIGN.md §2.2 的依赖方向变成可执行断言。
    # 放在 CTest 里是因为"人忘了跑脚本"比"人忘了写规则"更常见。
    add_test(NAME arch
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/check_arch.py)
    set_tests_properties(arch PROPERTIES
                         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
                         LABELS "arch")

    # 协议文档：docs/PROTOCOL.md 的帧类型表必须与 Frame.h 的枚举逐项对应。
    add_test(NAME protocol_doc
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/check_protocol_doc.py)
    set_tests_properties(protocol_doc PROPERTIES
                         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
                         LABELS "docs")

    # 传输状态机：PROTOCOL.md §8 的状态表/转移表必须与 StateMachine.h 一致。
    add_test(NAME transition_doc
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/check_transition_doc.py)
    set_tests_properties(transition_doc PROPERTIES
                         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
                         LABELS "docs")

    # 三进程集成测试（docs/DESIGN.md §3.5）。
    #
    # 这是**唯一**能验证"跨进程"这一维度的测试：其余测试都在一个进程里
    # 把发送端和接收端接起来，于是真实 socket、真实 TCP 缓冲、真实进程
    # 退出与句柄占用全都测不到——而本阶段修掉的几个致命缺陷（FrameReader
    # 的 O(n²) 拷贝、SendWindow 的重传饥饿、残片污染）恰恰只有真进程才能
    # 暴露出来。
    #
    # 用 --quick 挂进 CTest：200MB/1GB 两个 slow 场景加起来要跑十几分钟，
    # 放进默认测试集会让人不愿意跑 ctest。需要完整覆盖时手工跑不带 --quick。
    add_test(NAME e2e_quick
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/e2e/run_e2e.py --quick
                     --bin ${CMAKE_BINARY_DIR}/bin)
    set_tests_properties(e2e_quick PROPERTIES
                         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
                         TIMEOUT 900
                         LABELS "e2e")

    # GUI 桥接层的冒烟：无窗口的 gui_smoke 真连一次中继、自投列举一次。
    # 只在开了 GUI 才有这个目标。
    if(TARGET gui_smoke)
        add_test(NAME gui_smoke
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/e2e/run_gui_smoke.py
                         --bin ${CMAKE_BINARY_DIR}/bin)
        set_tests_properties(gui_smoke PROPERTIES
                             WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
                             TIMEOUT 120
                             LABELS "e2e")
    endif()

    # 窗口级用例（对照表的拖放 + 配置保存）。离屏平台：CI 上没有桌面，
    # 也不该在跑测试时弹窗。
    if(TARGET gui_widgets)
        add_test(NAME gui_widgets COMMAND gui_widgets)
        set_tests_properties(gui_widgets PROPERTIES
                             ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
                             TIMEOUT 120
                             LABELS "gui")
    endif()
else()
    message(WARNING "未找到 Python3，跳过架构与协议文档检查")
endif()
