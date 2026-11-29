# common：最底层的共用件
#
# 这里的代码**不允许**依赖 filestore / core / app / server / cli 中的任何一个。
# 依赖方向只能是 filestore → common、core → common。
# 这条规则由 tools/check_arch.py 的 R6 强制。
#
# 放什么：
#   Status / ErrorCode     错误类型，跨模块共用同一套码
#   crypto/                SHA-256、HMAC、PBKDF2、AES-256-GCM
#   console/               终端编码适配（UTF-8 → Windows 控制台宽字符）
#
# 不放什么：
#   任何与业务语义有关的东西。这里只应该有"纯函数 + 纯数据结构 / 纯平台原语"，
#   不出现文件存取、网络、线程、业务日志。这样它才能被任何层安全地依赖。
#   终端编码适配之所以在这里：它不承载任何业务语义，而 cli 与 server 都需要
#   它——放在任一上层都会逼另一个反向依赖。

add_library(relayer_common STATIC
    src/Status.cpp
    src/Console.cpp
    src/TimerResolution.cpp
    src/crypto/Sha256.cpp
    src/crypto/Aes256Gcm.cpp
    src/crypto/Random.cpp
    src/compress/Deflate.cpp
)

target_include_directories(relayer_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# miniz：deflate/inflate。同样是"纯原语"，谁都能用；放在这一层之后，核心库
# 的头文件里不再出现 tdefl/tinfl 的任何类型。
target_link_libraries(relayer_common PUBLIC relayer_miniz_impl)

relayer_set_warnings(relayer_common)

# common 在 Debug 下仍然开 -O2。
#
# 理由只有一个：PBKDF2 是纯粹的计算密集循环，-O0 比 -O2 慢约 8 倍。迭代数
# 提到 60 万之后，一次握手在 -O0 下要 4 秒，而 ctest 里的 AuthTest 有几十个
# 用例、e2e 有二十几个场景，每个都要握手——整套测试会从几分钟变成十几分钟。
#
# 为什么不整体提高 Debug 的优化级别：那会让"用 -O0 照出竞态"这个前提失效，
# 而 Debug 存在的意义正是抓 Release 靠时序躲过的问题（见 MEMORY.md）。
# 这一层只有纯原语（Status / crypto / deflate / 定时器精度），没有业务逻辑，
# 也不需要单步调试；业务代码仍然一律 -O0。
target_compile_options(relayer_common PRIVATE "$<$<CONFIG:Debug>:-O2>")

if(WIN32)
    # timeBeginPeriod：把系统定时器分辨率从 15.6ms 提到 1ms。传输引擎的推进
    # 完全按 tick 走，默认分辨率会把每次 tick 向上取整到 15.6ms，吞吐因此
    # 被钉死（实测 25-48 MB/s）。见 TimerResolution.h 里的详细说明。
    #
    # bcrypt：BCryptGenRandom（平台 CSPRNG）。它是 common 自己的依赖——
    # 随机数下沉到这一层之后，common 不再能靠 core 的 relayer_platform
    # 顺带把这个库带进来（common 是最底层，谁也不能依赖）。
    target_link_libraries(relayer_common PUBLIC winmm bcrypt)
endif()
