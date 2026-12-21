;==============================================================================
; setup.iss — 「大伟鼓谱 MuseScore 音频播放器」Windows 安装器（Inno Setup）
;
; 由 GitHub Actions 调用：
;   ISCC.exe installer\windows\setup.iss
; 本机（macOS）无法编译 Inno 脚本，一切以 CI 结果为准。
;
; 安装目标：C:\Program Files\Common Files\VST3\大伟鼓谱MuseScore音频播放器.vst3\
;   —— 这是 VST3 的【系统级】标准目录，MuseScore 等所有宿主、所有账号都能扫到。
;   ⚠️ 目录名必须与 macOS 端一致用中文：MuseScore 把 .vst3 文件夹名直接当成
;      插件显示名（以及乐谱里存的插件 id），英文目录名会让 Windows 端显示成
;      DaweiDrumScore，和 Mac 端的中文名对不上。旧目录名在 [InstallDelete] 里清掉。
;
; 想改用中文安装向导：把简体中文语言包（ChineseSimplified.isl，非官方翻译，
;   需匹配 Inno 版本）放到本目录，然后把下面 [Languages] 段换成：
;   Name: "cn"; MessagesFile: "compiler:Languages\ChineseSimplified.isl"
;==============================================================================

; 构建目录（相对本 .iss 文件）：<仓库根>/build
#ifndef MyBuildDir
  #define MyBuildDir "..\..\build"
#endif

#define MyAppName      "大伟鼓谱 MuseScore 音频播放器"
#define MyAppVersion   "1.3.0"
#define MyAppPublisher "大伟鼓谱"
#define MyVst3Folder   "大伟鼓谱MuseScore音频播放器.vst3"
; 作者 B 站主页。⭐ 与插件里页脚宣传语的跳转地址必须一致 ——
;    三端 + 安装器的地址都来自同一个语义，改地址时【四处一起改】：
;      · source/gui.h  ap::kBrandHomeUrl（插件三端共用）
;      · 本文件的 MySiteUrl（Windows 安装器）
;      · make_pkg.sh 生成的安装说明（macOS）
;      · pkg/resources/{welcome,conclusion}.html（macOS 安装器页面）
#define MySiteUrl      "https://space.bilibili.com/65320474"

[Setup]
; AppId 是卸载识别的唯一键，一旦发布【不要改】，否则升级会被当成两个软件
AppId={{8F3A9C21-4B7E-4D6A-9C15-7E2B04A6D913}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppSupportURL={#MySiteUrl}
DefaultDirName={commoncf64}\VST3
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=no
OutputDir={#MyBuildDir}\setup-out
OutputBaseFilename=DaweiDrumScore-Setup-{#MyAppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
Uninstallable=yes
UninstallDisplayName={#MyAppName}
UninstallDisplayIcon={app}\{#MyVst3Folder}\PlugIn.ico
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"

[Files]
; 整个 .vst3 bundle 原样拷过去（含 x86_64-win 内核 + moduleinfo.json + 图标）
Source: "{#MyBuildDir}\VST3\Release\{#MyVst3Folder}\*"; \
    DestDir: "{app}\{#MyVst3Folder}"; \
    Flags: ignoreversion recursesubdirs createallsubdirs

[InstallDelete]
; ⭐ 装新版本前，先把旧版本整个删掉（用户实测反馈：升级后老版本没清干净）。
;   Inno 默认只做「同名文件覆盖」—— 旧 bundle 里多出来的文件会残留，
;   而且我们改过一次 bundle 名（APLAY → DaweiDrumScore），旧目录会一直留在
;   VST3 扫描目录里，被 MuseScore 当成【另一个插件】列出来。
;   先删干净再放新文件，才能保证装完的 bundle 内容 100% 来自本安装包。
Type: filesandordirs; Name: "{app}\{#MyVst3Folder}"
Type: filesandordirs; Name: "{app}\DaweiDrumScore.vst3"
Type: filesandordirs; Name: "{app}\APLAY.vst3"

[UninstallDelete]
; Inno 不追踪运行时生成的文件，卸载时把整个 bundle 目录清掉，避免残留
Type: filesandordirs; Name: "{app}\{#MyVst3Folder}"

[Run]
Filename: "{#MySiteUrl}"; \
    Description: "关注 B 站「大伟鼓谱」（鼓谱 / 教学 / 伴奏持续更新）"; \
    Flags: postinstall shellexec nowait skipifsilent unchecked

[Code]
// 安装前提示：若 MuseScore 正在运行，插件文件可能被占用
function InitializeSetup(): Boolean;
begin
  Result := True;
end;
