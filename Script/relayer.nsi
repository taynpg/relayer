; ============================================================
; relayer NSIS 打包脚本 (需要 NSIS 3.x, Unicode)
;
; 用法(六个参数均必填, 未传入时编译报错退出):
;   makensis.exe /DSRC_BIN_DIR="<exe所在目录>" /DOUT_DIR="<安装包输出目录>" \
;                /DPRODUCT_VERSION="<版本号>" /DBUILD_MARK="<release或dev>" \
;                /DCOMMIT_ID="<commit短哈希,8位>" /DICON_DIR="<ico所在目录>" relayer.nsi
;
;   例(写在一行, 路径含空格时加引号):
;     makensis.exe /DSRC_BIN_DIR="D:\Git\relayer\build-pack-release\bin" /DOUT_DIR="D:\Git\relayer\build-pack-release" /DPRODUCT_VERSION="2.0.0" /DBUILD_MARK="release" /DCOMMIT_ID="abc12345" /DICON_DIR="D:\Git\relayer\app\Resource" relayer.nsi
;
; 产物: OUT_DIR\relayer-setup-x64-v<版本>-<release或dev>-<commit>.exe
;
; 安装行为:
;   - 用户级安装, 不需要管理员权限(RequestExecutionLevel user)
;   - 默认安装到 当前用户目录\relayer, 即 %USERPROFILE%\relayer
;   - 桌面快捷方式: relayer -> relayer.exe（图形客户端）, relayerd -> relayerd.exe（中继服务）
;   - 写入 HKCU 卸载信息, 可在"应用和功能"中卸载, 安装目录内提供 Uninstall.exe
; ============================================================

Unicode true
ManifestDPIAware true

; ---------------- 必填参数(命令行 /D 传入, 未传则报错退出) ----------------
!ifndef SRC_BIN_DIR
  !define SRC_BIN_DIR ""
!endif
!ifndef OUT_DIR
  !define OUT_DIR ""
!endif
!ifndef PRODUCT_VERSION
  !define PRODUCT_VERSION ""
!endif
!ifndef COMMIT_ID
  !define COMMIT_ID ""
!endif
!ifndef BUILD_MARK
  !define BUILD_MARK ""
!endif
!ifndef ICON_DIR
  !define ICON_DIR ""
!endif

!if "${SRC_BIN_DIR}" == ""
  !error "缺少 SRC_BIN_DIR(exe所在目录). 用法见文件头注释"
!endif
!if "${OUT_DIR}" == ""
  !error "缺少 OUT_DIR(安装包输出目录). 用法见文件头注释"
!endif
!if "${PRODUCT_VERSION}" == ""
  !error "缺少 PRODUCT_VERSION(版本号). 用法见文件头注释"
!endif
!if "${BUILD_MARK}" == ""
  !error "缺少 BUILD_MARK(release或dev). 用法见文件头注释"
!endif
!if "${COMMIT_ID}" == ""
  !error "缺少 COMMIT_ID(commit短哈希8位). 用法见文件头注释"
!endif
!if "${ICON_DIR}" == ""
  !error "缺少 ICON_DIR(ico所在目录, 一般是 app\Resource). 用法见文件头注释"
!endif

!define PRODUCT_NAME "relayer"
!define GUI_EXE "relayer.exe"
!define SERVER_EXE "relayerd.exe"
!define CLI_EXE "relayer-cli.exe"
!define APP_KEY "Software\${PRODUCT_NAME}"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}"

; ---------------- 安装包基本设置 ----------------
Name "${PRODUCT_NAME} ${PRODUCT_VERSION}"
OutFile "${OUT_DIR}\${PRODUCT_NAME}-setup-x64-v${PRODUCT_VERSION}-${BUILD_MARK}-${COMMIT_ID}.exe"
InstallDir "$PROFILE\relayer"                     ; 默认: 当前用户目录\relayer
InstallDirRegKey HKCU "${APP_KEY}" "InstallDir"   ; 二次安装时记住上次目录
RequestExecutionLevel user                        ; 用户级安装, 不弹 UAC
SetCompressor /SOLID lzma

; ---------------- 页面 ----------------
!include "MUI2.nsh"

!define MUI_ABORTWARNING
!define MUI_ICON "${ICON_DIR}\Gui.ico"
!define MUI_UNICON "${ICON_DIR}\Gui.ico"
!define MUI_FINISHPAGE_RUN "$INSTDIR\${GUI_EXE}"
!define MUI_FINISHPAGE_RUN_TEXT "启动 relayer"

!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "SimpChinese"

; ---------------- 辅助宏 ----------------
; 结束正在运行的程序, 防止文件被占用导致复制/删除失败
!macro KillApp exeName
  nsExec::ExecToLog 'taskkill /F /IM "${exeName}"'
  Pop $0
!macroend

; ---------------- 安装 ----------------
Section "Install"
  !insertmacro KillApp "${GUI_EXE}"
  !insertmacro KillApp "${SERVER_EXE}"
  !insertmacro KillApp "${CLI_EXE}"

  SetOutPath "$INSTDIR"
  ; 复制源目录下所有文件(含子目录: platforms/ 插件、licenses/ 等)
  File /r "${SRC_BIN_DIR}\*.*"

  ; 桌面快捷方式
  CreateShortCut "$DESKTOP\relayer.lnk" "$INSTDIR\${GUI_EXE}"
  CreateShortCut "$DESKTOP\relayerd.lnk" "$INSTDIR\${SERVER_EXE}"

  ; 卸载程序 + 记住安装目录
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  WriteRegStr HKCU "${APP_KEY}" "InstallDir" "$INSTDIR"

  ; "应用和功能"卸载入口
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${PRODUCT_NAME} ${PRODUCT_VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "${PRODUCT_NAME}"
  WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\${GUI_EXE}"
  WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" "$\"$INSTDIR\Uninstall.exe$\""
  WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" "$\"$INSTDIR\Uninstall.exe$\" /S"
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
SectionEnd

; ---------------- 卸载 ----------------
Section "Uninstall"
  !insertmacro KillApp "${GUI_EXE}"
  !insertmacro KillApp "${SERVER_EXE}"
  !insertmacro KillApp "${CLI_EXE}"

  Delete "$DESKTOP\relayer.lnk"
  Delete "$DESKTOP\relayerd.lnk"

  ; 安装目录为独立目录, 整体清空
  RMDir /r "$INSTDIR"

  DeleteRegKey HKCU "${UNINST_KEY}"
  DeleteRegKey HKCU "${APP_KEY}"
SectionEnd
