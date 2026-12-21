//==============================================================================
// gui_linux.cpp — 中文界面（Linux / X11 + Xft 实现 VST3 IPlugView）
//
// 对应 macOS 的 gui.mm（AppKit）与 Windows 的 gui_win.cpp（Win32）。
// 三平台共用同一套 ap::PlugView::Backend 接口，外观与交互保持一致：
//   - 波形预览 + 可拖动播放头
//   - 带符号起始偏移（在波形上按住 Ctrl / Alt 拖动）
//   - 小节网格（BPM + 拍号）
//   - 顶部拍号条：按小节标出「N/M」，点方块改该小节的拍号（谱子里有拍号变化时
//     后面小节也能对上）
//   - 音量、缩放、全览、回到播放头、使用指南
//   - 拖入音频文件 / 点按钮选文件
//
// 为什么不用 GTK / VSTGUI：
//   VST3 SDK 的 VSTGUI 没下载；GTK 会给用户端带来一堆运行时依赖。
//   这里直接用 X11 自绘（Xft 负责中文与抗锯齿字体），插件本身零额外依赖。
//
// 宿主集成：VST3 在 Linux 上通过 kPlatformTypeX11EmbedWindowID 传父窗口 ID，
//   我们在自己的 X connection 上创建子窗口挂上去。
//
// 线程模型（与 Mac/Win 不同，这里需要特意设计）：
//   宿主不保证实现 IRunLoop，所以不依赖它。改为：
//     - 进程内先调 XInitThreads()，让 Xlib 支持多线程加锁；
//     - 起一个后台线程，独占处理 X 事件 + 定时重绘（约 30Hz）；
//     - 主线程（宿主的 GUI 线程）只在 attached/onSize/removed 里
//       用 XLockDisplay 短暂操作窗口尺寸。
//   X11 绘图本身不做双缓冲会闪，这里用 Pixmap 离屏绘制再整体拷贝。
//==============================================================================
#include "gui.h"
#include "update.h"
#include "crashguard.h"   // ap::crashLog：跟随疑似失效时落一条日志

#include <atomic>
#include <mutex>
#include <thread>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>      // size_t
#include <cstdint>      // uintptr_t（宿主传进来的 X11 Window 句柄还原）
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

//------------------------------------------------------------------------------
// 尺寸与颜色
//
// ⭐ 面板不再写死：布局由 layoutAll() 按【实际窗口尺寸】重算 —— 宿主给多宽，
//    波形区就跟着多宽（音频工具最需要横向分辨率）。
// ⚠️ 面板尺寸【由宿主决定】：MuseScore 4.x 会把编辑器窗口的 min/max 设成同一个值
//    （钉死），既不显示缩放边框、也从不调用 canResize() —— 别对外承诺「能拖窗口边缘」。
//    · kPanelW/H    = 默认尺寸（宽度 340 → 680）
//    · kPanel*Min   = 下限（宽度沿用旧的 340，所有控件在那时刚好排得下）
//    · kPanel*Max   = 上限（挡住宿主报来的荒唐尺寸）
//------------------------------------------------------------------------------
const int kPanelW = 680;   ///< 默认面板宽
const int kPanelH = 384;   ///< 默认面板高（含底部 B 站署名）
const int kPanelWMin = 340;
const int kPanelHMin = 384;
const int kPanelWMax = 1700;
const int kPanelHMax = 1200;

// 波形区（由 layoutAll() 重算，不是常量 —— 宽度跟着面板走）
int kWaveX  = 10;
int kWaveY  = 34;
int kWaveW  = 320;
int kWaveH  = 118;

struct RGB8 { unsigned char r, g, b; };

const RGB8 kBg        = { 240, 240, 244 };
const RGB8 kWaveBg    = {  24,  24,  28 };
const RGB8 kWaveLine  = {  90, 190, 255 };
const RGB8 kBarLine   = { 255, 190,  90 };
const RGB8 kBeatLine  = { 110, 110, 120 };
const RGB8 kNumText   = { 255, 210, 130 };
const RGB8 kScoreHead = {  80, 220, 120 };
const RGB8 kAudioHead = { 255,  90,  90 };
const RGB8 kOffsetSh  = {  70,  40,  20 };
const RGB8 kText      = {  40,  40,  48 };
const RGB8 kTextDim   = { 120, 120, 130 };
const RGB8 kBtnFace   = { 225, 225, 232 };
const RGB8 kBtnEdge   = { 165, 165, 178 };
const RGB8 kBtnDown   = { 200, 200, 212 };
const RGB8 kBtnHot    = { 236, 236, 244 };
const RGB8 kCheckOn   = {  70, 130, 220 };
const RGB8 kBiliPink  = { 214,  51, 108 };
const RGB8 kWhite     = { 255, 255, 255 };

// 拍号条 / 拍号弹层（见 kTsStripH 处说明）
const RGB8 kTsStripBg  = {  22,  22,  26 };   ///< 拍号条底色（与波形区同为深色）
const RGB8 kTsStripSep = {  61,  61,  68 };   ///< 条的下沿分隔线
const RGB8 kTsBoxBg    = {  66,  70,  82 };   ///< 普通方块（未变拍号）
const RGB8 kTsSel      = { 250, 173,  51 };   ///< 变化点方块 / 弹层选中项（橙）
const RGB8 kTsRemove   = { 176,  74,  74 };   ///< 弹层「取消该小节的变化」

//------------------------------------------------------------------------------
// 控件矩形（与 Windows 版一一对应，便于对照维护）
//
// ⚠️ 这些【不是常量】—— 由 X11View::layoutAll() 按当前窗口尺寸重算。
//    下面给的初值就是 340×384 下的旧布局（GUI 还没建好时的兜底值）。
//------------------------------------------------------------------------------
struct Rect
{
    int x, y, w, h;
    bool hit (int px, int py) const
    {
        return px >= x && py >= y && px < x + w && py < y + h;
    }
};

Rect rOpenBtn  = { 240,   6,  90, 24 };
Rect rHelpBtn  = { 172,   6,  62, 24 };   ///< 「？帮助」：唤出使用指南覆盖层
Rect rUpdateBtn = { 120,  6,  46, 24 };   ///< 「更新」：检测更新 / 红点
Rect rTime     = {  10, 158,  92, 18 };
Rect rZoomOut  = { 104, 155,  38, 22 };
Rect rZoomIn   = { 144, 155,  38, 22 };
Rect rZoomFit  = { 184, 155,  38, 22 };
Rect rBack     = { 224, 155,  80, 22 };
Rect rGridChk  = {  10, 182,  62, 20 };
Rect rNumChk   = {  74, 182,  72, 20 };
Rect rOffset   = { 150, 182, 126, 18 };
Rect rOffsetZero = { 280, 182, 50, 20 };  ///< 「归零」：起始偏移一键清零
Rect rHint     = {  10, 204, 320, 18 };
Rect rBpmBox   = {  46, 226,  44, 22 };
Rect rBpmUp    = {  91, 226,  18, 11 };
Rect rBpmDown  = {  91, 237,  18, 11 };
Rect rTimeSig  = { 150, 224,  70, 22 };
Rect rSrc      = { 228, 226, 106, 18 };
Rect rVolume   = {  46, 252, 188, 24 };
Rect rVolLabel = { 238, 254,  52, 18 };
Rect rFile     = {  10, 280, 320, 18 };
Rect rStatus   = {  10, 300, 130, 18 };
Rect rFmt      = { 140, 300, 190, 18 };
Rect rBrand    = {  10, 358, 320, 18 };

//------------------------------------------------------------------------------
// 分家检测阈值（秒）
//
// 正常播放时「音频实际播到哪」与「谱面位置 + 偏移」只差一个音频缓冲的量级
// （几十毫秒）。超过这个值就认为跟随出了问题，波形区右上角会亮出红色错位徽标，
// 提示用户点「回到播放头」一键修复。
// 与 macOS / Windows 端取同一个值，别各写各的。
//------------------------------------------------------------------------------
const double kDivergenceWarnSec = 0.25;

//---- 「点完『回到播放头』仍然错位」的判定窗口 ----------------------------------
// 正常点一下就对齐了。若这么久之内又错位，说明偏差不是一次能纠正的，而是某个
// 跟随条件**持续**为假 —— 再点按钮也没用，徽标文案升级为「建议重启插件」，
// 并记一条日志（带冷却，避免抖动着刷屏）。
// ⚠️ 这里只做「提示升级」，绝不自动 seek：0.25 秒的偏差等于十几个音频块，
//    属结构性故障，自动 seek 会下一块又错开 → 每几十毫秒拉一次 → 音频发抖。
//    （跳变场景的自动硬 seek 在 aplaysdk.cpp 的 captureHostTimeline 里。）
const double kFollowFailWindowSec = 3.0;
const double kFollowFailLogGapSec = 5.0;

//---- 视野自动跟随（与 macOS / Windows 端同一套规则，见 followPlayheadTo）------
// ① 用户手动操作（拖波形 / 缩放 / 滚轮）后暂停跟随 2 秒；
// ② 播放头远在画面之外（超一整个屏）→ 不追，绝不把用户的视野抢回来；
// ③ 唯一例外：相邻两帧的【谱面位置】差 > kHostJumpSec，即宿主自己跳转了
//    （点小节 / 循环回卷 / 拖播放头）—— 那种情况用户正等着画面跟过去。
const double kHostJumpSec      = 0.25;
const double kUserScrollHoldSec = 2.0;

//---- 新载入音频的默认视野 ----------------------------------------------------
// 不默认「整曲全览」：全览时波峰糊成一片，看不清鼓点，用户每次都得先手动放大
// 好多下。默认直接给 8 秒视野（≈4 小节 @120BPM 4/4），一打开就能看清对齐状况。
// 曲长不足 8 秒时回落到全览（见 afterLoad）。三端同名同值。
const double kDefaultViewSpanSec = 8.0;

// 拍号选项（与 macOS / Windows 端一致）
struct TimeSig { const char* label; int beats; int denom; };
const TimeSig kTimeSigs[] = {
    { "4/4",  4, 4 }, { "3/4",  3, 4 }, { "2/4",  2, 4 }, { "5/4",  5, 4 },
    { "6/8",  6, 8 }, { "7/8",  7, 8 }, { "9/8",  9, 8 }, { "12/8", 12, 8 },
};
const int kTimeSigCount = static_cast<int> (sizeof (kTimeSigs) / sizeof (kTimeSigs[0]));

//---- 拍号条（波形区顶部那一条）----------------------------------------------
// 谱子里出现拍号变化时（前 8 小节 4/4、之后转 3/4），网格必须【逐小节】按当时
// 生效的拍号算各小节长度，否则变化点之后的小节线会全部错位。逐小节推进的算法
// 在 gui.h 的 ap::buildBars()（三端共用同一份，见 MEMORY 铁律 9）。
//
// 顶部这一条就是用来「看 / 改每小节拍号」的：每个小节一个「N/M」方块，变化点
// 用橙色高亮，点方块弹出设置面板。
//
// ⚠️ 条是从波形区【内部让出来的】：kWaveY 不动，波形内容从 kWaveY + kTsStripH 起
//    画。动 kWaveY 会连带动整个布局、帮助覆盖层的行数预算与验证器。
const int kTsStripH = 22;   ///< 拍号条高
const int kTsBoxH   = 15;   ///< 方块高
const int kTsBoxGap = 4;    ///< 相邻方块最小间隔（太挤就跳过不画）

// 弹层候选（与 macOS / Windows 端一致）：分子取常用值，分母只留 2/4/8/16。
const int kTsBeatChoices[]  = { 2, 3, 4, 5, 6, 7, 9, 12 };
const int kTsDenomChoices[] = { 2, 4, 8, 16 };
const int kTsBeatChoiceCount  = static_cast<int> (sizeof (kTsBeatChoices)  / sizeof (kTsBeatChoices[0]));
const int kTsDenomChoiceCount = static_cast<int> (sizeof (kTsDenomChoices) / sizeof (kTsDenomChoices[0]));

/// 拍号条上的一个方块（布局结果；绘制与点击命中共用同一份）
struct TsStripBox
{
    Rect rc;
    int  bar     = 1;
    int  beats   = 4;
    int  denom   = 4;
    bool changed = false;   ///< 是不是拍号变化点
    double bpm   = 120.0;   ///< 该小节生效的 BPM
    bool bpmChanged = false; ///< 是不是 BPM 变化点
};

/// 弹层上的一个按钮
struct TsPopupBtn
{
    Rect rc;
    int  kind  = 0;   ///< 0 分子，1 分母，2 BPM −，3 BPM ＋，4 取消拍号变化，5 取消速度变化
    int  value = 0;
};

struct UpPopupBtn { Rect rc {}; int action = 0; };   ///< 0 关闭 1 检测 2 下载 3 发布页
enum
{
    kUpIdle = 0, kUpChecking = 1, kUpLatest = 2, kUpAvailable = 3,
    kUpDownloading = 4, kUpDownloadFailed = 5, kUpInstalling = 6,
    kUpInstallFailed = 7, kUpInstalled = 8
};

//------------------------------------------------------------------------------
std::string formatTime (double sec)
{
    if (sec < 0.0)
        sec = 0.0;
    const int total = static_cast<int> (sec + 0.5);
    char buf[32];
    std::snprintf (buf, sizeof buf, "%d:%02d", total / 60, total % 60);
    return std::string (buf);
}

double nowSec ()
{
    struct timeval tv {};
    ::gettimeofday (&tv, nullptr);
    return static_cast<double> (tv.tv_sec) + static_cast<double> (tv.tv_usec) / 1e6;
}

// file:///path/to/x.mp3 → /path/to/x.mp3（含 %XX 反转义）
std::string uriToPath (const std::string& uri)
{
    std::string s = uri;
    // 去掉行尾 \r
    while (!s.empty () && (s.back () == '\r' || s.back () == '\n'))
        s.pop_back ();

    const std::string prefix = "file://";
    if (s.compare (0, prefix.size (), prefix) == 0)
        s = s.substr (prefix.size ());

    std::string out;
    out.reserve (s.size ());
    for (size_t i = 0; i < s.size (); ++i)
    {
        if (s[i] == '%' && i + 2 < s.size () &&
            std::isxdigit (static_cast<unsigned char> (s[i + 1])) &&
            std::isxdigit (static_cast<unsigned char> (s[i + 2])))
        {
            const auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                c = static_cast<char> (std::tolower (static_cast<unsigned char> (c)));
                return c - 'a' + 10;
            };
            out.push_back (static_cast<char> (hex (s[i + 1]) * 16 + hex (s[i + 2])));
            i += 2;
        }
        else
        {
            out.push_back (s[i]);
        }
    }
    return out;
}

bool isAudioFile (const std::string& name)
{
    const size_t dot = name.find_last_of ('.');
    if (dot == std::string::npos)
        return false;
    std::string e = name.substr (dot);
    for (char& c : e)
        c = static_cast<char> (std::tolower (static_cast<unsigned char> (c)));
    return e == ".mp3" || e == ".wav" || e == ".wave" || e == ".flac"
        || e == ".ogg" || e == ".oga";
}

} // namespace

namespace ap {

//==============================================================================
// X11 视图
//==============================================================================
class X11View
{
public:
    explicit X11View (PlugView::Backend* backend) : m_backend (backend)
    {
        // ⭐ 视图是「关掉编辑器再打开」时重建的，而拍号存在后端（Processor）里。
        //    不回读就会出现「网格按 12/8 画、按钮上却写着 4/4」，而且点一下会从
        //    错误的项开始循环。BPM 不需要回读 —— 显示值是每次绘制时算的。
        syncTimeSigFromBackend ();

        // ⭐ 视野也要回读：关掉编辑器再打开时后端里还存着「上次放大到多少、
        //    正看着哪一段」，不回读就退回默认视野（用户实测反馈的就是这个）。
        restoreViewState ();
    }
    ~X11View () { destroy (); }

    bool create (Window parent, int w, int h);
    void destroy ();
    void resize (int w, int h);

    Window window () const { return m_win; }

    // 当前面板尺寸。getSize 必须如实汇报它 —— 宿主随时会来问「你现在多大」；这时
    // 若还报「默认尺寸」，宿主会照着旧尺寸折腾窗口，当前宽度就被弹回去。
    int panelW () const { return m_w; }
    int panelH () const { return m_h; }

private:
    //---- 线程 ----------------------------------------------------------
    static void* threadEntry (void* self);
    void runLoop ();

    //---- 绘制 ----------------------------------------------------------
    void paint ();
    void drawWaveArea (XftDraw* xd);
    void drawControls (XftDraw* xd);
    void drawBrowser (XftDraw* xd);
    void drawHelp (XftDraw* xd);
    /// 拍号设置弹层（画在所有内容之上）
    void paintTimeSigPopup (XftDraw* xd);

    void fillRect (Drawable d, const Rect& r, unsigned long pixel);
    void frameRect (Drawable d, const Rect& r, unsigned long pixel);
    void drawText (XftDraw* xd, int x, int baseline, const char* utf8,
                   XftColor* color, XftFont* font);
    void drawTextCentered (XftDraw* xd, const Rect& r, const char* utf8,
                           XftColor* color, XftFont* font);

    void button (XftDraw* xd, const Rect& r, const char* label, int id);
    void checkbox (XftDraw* xd, const Rect& r, const char* label, bool on, int id);

    //---- 坐标换算 ------------------------------------------------------
    double xToSec (int x) const;
    int    secToX (double sec) const;

    //---- 交互 ----------------------------------------------------------
    void onButtonPress (int x, int y, unsigned state);
    void onButtonRelease (int x, int y, unsigned state);
    void onMotion (int x, int y, unsigned state);
    void onScroll (int x, int y, int dir, unsigned state, bool horizontal = false);

    void actionFor (int id);
    void zoomBy (double factor, double centerSec);
    void zoomFit ();
    /// 把视野挪到 sec（播放头落在画面 25% 处）。用于「回到播放头」。
    void centerViewOn (double sec);
    /// 按当前窗口尺寸重算所有控件矩形（面板尺寸由宿主决定）。
    void layoutAll ();
    //---- 视野自动跟随（规则见 kHostJumpSec 处的说明）----
    void markUserScrolling ();
    void recoverAutoFollow (double now);
    /// 返回值 = 视野是否真的动了（动了就要重绘）。
    bool followPlayheadTo (double audioSec, bool allowJump);
    /// 显示/隐藏使用指南覆盖层。
    void toggleHelp ();
    void clampView ();
    /// 视野左界 = min(0, 起始偏移)：负偏移时第 1 小节在音频 0 秒左侧，允许滚过去
    double viewMinSec () const;
    void afterLoad ();
    /// ⭐ 视图重建后把后端里存的视野读回来（见实现处的说明）
    void restoreViewState ();
    /// 新载入音频的默认视野（afterLoad 与 restoreViewState 共用，避免两份规则漂移）
    void applyDefaultView ();
    /// 从后端回读拍号并选中对应项（见构造处的说明）
    void syncTimeSigFromBackend ();

    //---- 拍号条 / 拍号变化 ---------------------------------------------
    /// 逐小节推进生成视野内的小节表（算法调用 gui.h 的 ap::buildBars）
    void rebuildBars (std::vector<ap::BarMark>& out) const;
    /// 当前视野下拍号条的方块布局（绘制与点击命中共用这一份）
    std::vector<TsStripBox> tsStripBoxes () const;
    void drawTimeSigStrip (const std::vector<TsStripBox>& boxes);
    /// 命中拍号条上的方块 → 返回其小节号
    bool waveTimeSigBoxAt (int x, int y, int& bar) const;
    /// 该小节【实际生效】的拍号（含前面小节的变化）+ 本小节是否有变化
    void timeSigAtBar (int bar, int& beats, int& denom, bool& hasChange) const;
    /// 不含本小节自身变化的「继承值」（用来判断用户选的其实就是继承值 → 等于取消）
    void inheritedTimeSigAtBar (int bar, int& beats, int& denom) const;
    void openTimeSigPopup (int bar);
    void closeTimeSigPopup ();
    void applyTimeSigChange (int bar, int beats, int denom);
    void removeTimeSigChange (int bar);
    /// 该小节生效的 BPM 与「是否有 BPM 变化」
    void bpmAtBar (int bar, double& bpm, bool& hasChange) const;
    double inheritedBpmAtBar (int bar) const;
    void applyBpmChange (int bar, double bpm);
    void removeBpmChange (int bar);
    /// 按后端当前值刷新弹层显示（拍号 + 速度）
    void syncTsPopupFields (int bar);
    void layoutTsPopup ();
    /// 弹层可见时，点击先交给它；返回 true = 事件已被吃掉
    bool onTimeSigPopupClick (int x, int y, unsigned state);
    //---- 检测更新 ----
    void toggleUpdatePopup ();
    void closeUpdatePopup ();
    void paintUpdatePopup (XftDraw* xd);
    bool onUpdatePopupClick (int x, int y, unsigned state);
    void layoutUpdatePopup ();
    void startUpdateCheck (bool silent);
    void startUpdateDownload ();
    void pumpUpdateSignal ();
    bool m_upPopupVisible = false;
    int  m_upState = kUpIdle;
    bool m_upHasNew = false;
    bool m_upBusy = false;
    bool m_upAutoChecked = false;
    std::string m_upVersion, m_upDetail, m_upAssetUrl, m_upSha, m_upTag;
    long long m_upSize = 0;
    std::atomic<int> m_upSignal { 0 };   ///< 1 检查结果到了 2 下载结果到了
    std::string m_upSignalBody;
    std::mutex m_upMutex;
    std::vector<UpPopupBtn> m_upPopupBtns;
    Rect m_upPopupBox = { 0, 0, 0, 0 };

    void refreshCache ();

    //---- 拖放（XDND）---------------------------------------------------
    void setupDnd ();
    void handleDndClientMessage (const XClientMessageEvent& cm);
    void handleSelectionNotify (const XSelectionEvent& se);
    void sendDndStatus (Window source, bool accept);
    void finishDnd (Window source, bool ok);

    //---- 文件浏览器 ----------------------------------------------------
    void browserOpen ();
    void browserClick (int x, int y);
    void browserScroll (int dir);
    void browserEnter (const std::string& path);

    //---- X 资源 --------------------------------------------------------
    Display* m_dpy = nullptr;
    int      m_screen = 0;
    Window   m_win = 0;
    GC       m_gc = nullptr;
    Pixmap   m_pixmap = 0;
    XftDraw* m_xftDraw = nullptr;

    std::vector<unsigned long> m_px;      ///< 颜色像素表（下标 = 上面 RGB8 的顺序）
    std::vector<XftColor>      m_xftCol;

    XftFont* m_font = nullptr;
    XftFont* m_fontSmall = nullptr;
    XftFont* m_fontBold = nullptr;

    PlugView::Backend* m_backend = nullptr;

    //---- 状态 ----------------------------------------------------------
    int m_w = kPanelW;
    int m_h = kPanelH;

    double m_viewStart = 0.0;   ///< 视野起点（秒）
    double m_viewSpan  = 8.0;   ///< 视野跨度（秒）

    //---- 视野状态回存（关掉编辑器再打开要恢复到同一段视野）----
    // 视图每次打开都是新建的，视野得存在后端（Processor）里；runLoop 里发现视野
    // 变了就写回。改动入口很多（滚轮/拖动/缩放/全览/回到播放头/自动跟随），集中
    // 在一处比对才不会漏（见 MEMORY 铁律 9）。-1 = 还没写过。
    double m_pushedViewStart = -1.0;
    double m_pushedViewSpan  = -1.0;

    //---- 视野自动跟随（规则与 macOS / Windows 端一致）----
    bool   m_followScroll = true;     ///< 总开关（现阶段恒为 true）
    bool   m_userScrolling = false;   ///< 用户手动操作期间暂停跟随
    double m_lastUserScrollAt = 0.0;  ///< 用户最后一次手动操作的时刻（做超时恢复）
    bool   m_hasPrevPlayhead = false; ///< 是否已有上一帧谱面位置（判断宿主跳变）
    double m_prevPlayheadSec = 0.0;

    //---- 「点完『回到播放头』仍错位」检测（渲染循环维护，paint 只读）----
    double m_lastBackAt = -1.0e9;       ///< 上次点「回到播放头」的时刻（nowSec）
    bool   m_followFail = false;        ///< 是否处于「点了按钮仍错位」状态
    double m_followFailLoggedAt = -1.0e9;  ///< 上次为此写日志的时刻（做冷却）

    bool m_dragging = false;      ///< 波形区按住鼠标中
    bool m_dragOffset = false;    ///< true = 改起始偏移；false = 平移视野
    int  m_dragStartX = 0;
    double m_dragStartVal = 0.0;  ///< 拖动开始时被改的量（改偏移时 = offset，平移时 = viewStart）

    bool m_dragVolume = false;

    bool m_showGrid = true;
    bool m_showNumbers = true;
    int  m_timeSigIndex = 0;

    //---- 拍号条 / 弹层 ----
    int  m_tsBoxW = 0;              ///< 方块宽（create() 里按 "12/16" 实测，绘制与命中共用）
    bool m_tsPopupVisible   = false;
    int  m_tsPopupBar       = 1;
    int  m_tsPopupBeats     = 4;
    int  m_tsPopupDenom     = 4;
    bool m_tsPopupHasChange = false;
    double m_tsPopupBpm    = 120.0;
    bool m_tsPopupBpmHasChange = false;
    Rect m_tsPopupBpmBox = { 0, 0, 0, 0 };
    std::vector<TsPopupBtn> m_tsPopupBtns;   ///< 绘制与命中测试共用同一份
    Rect m_tsPopupBox = { 0, 0, 0, 0 };      ///< 弹层面板矩形

    /// 使用指南覆盖层是否可见。Linux 端整个界面都画在离屏 pixmap 上，
    /// 所以直接在最上层再画一遍就行，不需要 Windows 那种独立子窗口。
    bool m_helpVisible = false;

    int  m_hotId = 0;           ///< 鼠标悬停控件
    int  m_pressedId = 0;       ///< 按下的控件
    bool m_dirty = true;        ///< 需要重绘

    // 缓存（避免每帧重复取全局状态）
    double m_posSec = 0.0;
    double m_durSec = 0.0;
    std::string m_timeText = "0:00 / 0:00";
    std::string m_offsetText = "偏移 +0.00 秒";
    std::string m_volText = "100 %";
    std::string m_fileText = "未载入音频";
    std::string m_statusText = "○ 未载入";
    std::string m_srcText = "默认 120";
    std::string m_errText;

    PlugView::Backend::HostTimeline m_tl;

    //---- 文件浏览器 ----------------------------------------------------
    bool m_browserOpen = false;
    std::string m_browserDir;
    struct Entry { std::string name; bool isDir; };
    std::vector<Entry> m_entries;
    int m_browserScroll = 0;

    //---- 线程 ----------------------------------------------------------
    pthread_t m_thread = 0;
    bool m_threadRunning = false;
    volatile bool m_stopThread = false;

    //---- XDND ----------------------------------------------------------
    Atom m_aXdndAware = 0, m_aXdndEnter = 0, m_aXdndPosition = 0, m_aXdndStatus = 0;
    Atom m_aXdndDrop = 0, m_aXdndLeave = 0, m_aXdndFinished = 0;
    Atom m_aXdndSelection = 0, m_aXdndTypeList = 0, m_aTextUriList = 0;
    Atom m_aXdndActionCopy = 0;
    Window m_dndSource = 0;
    bool m_dndPending = false;

    // 颜色槽位（顺序必须与 create() 里填表的顺序一致）
    enum Col
    {
        CBg, CWaveBg, CWaveLine, CBarLine, CBeatLine, CNumText,
        CScoreHead, CAudioHead, COffsetSh, CText, CTextDim,
        CBtnFace, CBtnEdge, CBtnDown, CBtnHot, CCheckOn,
        CBiliPink, CWhite,
        CTsStripBg, CTsStripSep, CTsBoxBg, CTsSel, CTsRemove,
        CCount
    };
    unsigned long px (Col c) const { return m_px[static_cast<size_t> (c)]; }
    XftColor* xc (Col c) { return &m_xftCol[static_cast<size_t> (c)]; }

    // 控件 ID
    enum
    {
        ID_NONE = 0,
        ID_OPEN, ID_ZOOM_OUT, ID_ZOOM_IN, ID_ZOOM_FIT, ID_BACK, ID_HELP, ID_UPDATE,
        ID_OFFSET_ZERO,        // 「归零」：把起始偏移一键清零
        ID_GRID, ID_NUM, ID_BPM_BOX, ID_BPM_UP, ID_BPM_DOWN,
        ID_TIMESIG, ID_VOLUME,
        ID_BROWSER_UP, ID_BROWSER_CANCEL, ID_BROWSER_ITEM
    };
};

//------------------------------------------------------------------------------
// X 资源初始化
//------------------------------------------------------------------------------
bool X11View::create (Window parent, int w, int h)
{
    // 多线程访问 Xlib 前必须先初始化（进程内幂等）
    ::XInitThreads ();

    m_dpy = ::XOpenDisplay (nullptr);
    if (!m_dpy)
        return false;

    m_screen = DefaultScreen (m_dpy);
    m_w = w > 0 ? w : kPanelW;
    m_h = h > 0 ? h : kPanelH;
    if (m_w < kPanelWMin) m_w = kPanelWMin;
    if (m_h < kPanelHMin) m_h = kPanelHMin;
    if (m_w > kPanelWMax) m_w = kPanelWMax;
    if (m_h > kPanelHMax) m_h = kPanelHMax;
    layoutAll ();      // 先按窗口尺寸把控件矩形算好，后面绘制/命中都用它

    const unsigned long black = BlackPixel (m_dpy, m_screen);
    m_win = ::XCreateSimpleWindow (m_dpy, parent, 0, 0,
                                   static_cast<unsigned> (m_w),
                                   static_cast<unsigned> (m_h),
                                   0, black, black);
    if (!m_win)
        return false;

    ::XSelectInput (m_dpy, m_win,
                    ExposureMask | ButtonPressMask | ButtonReleaseMask |
                    PointerMotionMask | StructureNotifyMask |
                    EnterWindowMask | LeaveWindowMask | KeyPressMask);

    m_gc = ::XCreateGC (m_dpy, m_win, 0, nullptr);

    // 颜色表
    static const RGB8* const kPalette[] = {
        &kBg, &kWaveBg, &kWaveLine, &kBarLine, &kBeatLine, &kNumText,
        &kScoreHead, &kAudioHead, &kOffsetSh, &kText, &kTextDim,
        &kBtnFace, &kBtnEdge, &kBtnDown, &kBtnHot, &kCheckOn,
        &kBiliPink, &kWhite,
        &kTsStripBg, &kTsStripSep, &kTsBoxBg, &kTsSel, &kTsRemove
    };
    const Colormap cmap = DefaultColormap (m_dpy, m_screen);
    // 注意：Xft 的这几个 API 要的是非 const Visual*，不能写成 const 引用
    Visual* vis = DefaultVisual (m_dpy, m_screen);
    m_px.resize (CCount);
    m_xftCol.resize (CCount);
    for (int i = 0; i < CCount; ++i)
    {
        const RGB8& c = *kPalette[i];

        XColor xc8 {};
        xc8.red   = static_cast<unsigned short> (c.r * 257);
        xc8.green = static_cast<unsigned short> (c.g * 257);
        xc8.blue  = static_cast<unsigned short> (c.b * 257);
        xc8.flags = DoRed | DoGreen | DoBlue;
        m_px[static_cast<size_t> (i)] =
            ::XAllocColor (m_dpy, cmap, &xc8) ? xc8.pixel : black;

        XRenderColor rc {};
        rc.red   = static_cast<unsigned short> (c.r * 257);
        rc.green = static_cast<unsigned short> (c.g * 257);
        rc.blue  = static_cast<unsigned short> (c.b * 257);
        rc.alpha = 0xffff;
        ::XftColorAllocValue (m_dpy, vis, cmap, &rc, &m_xftCol[static_cast<size_t> (i)]);
    }

    // 字体：优先能显示中文的，逐级回退
    static const char* kFontPatterns[] = {
        "Noto Sans CJK SC-10",
        "Source Han Sans SC-10",
        "WenQuanYi Micro Hei-10",
        "WenQuanYi Zen Hei-10",
        "sans-10",
        "fixed-10"
    };
    for (const char* pat : kFontPatterns)
    {
        XftFont* f = ::XftFontOpenName (m_dpy, m_screen, pat);
        if (f) { m_font = f; break; }
    }
    if (!m_font)
        m_font = ::XftFontOpenName (m_dpy, m_screen, "*");

    static const char* kSmallPatterns[] = {
        "Noto Sans CJK SC-8", "WenQuanYi Micro Hei-8", "sans-8", "fixed-8"
    };
    for (const char* pat : kSmallPatterns)
    {
        XftFont* f = ::XftFontOpenName (m_dpy, m_screen, pat);
        if (f) { m_fontSmall = f; break; }
    }
    if (!m_fontSmall)
        m_fontSmall = m_font;

    static const char* kBoldPatterns[] = {
        "Noto Sans CJK SC:bold-11", "WenQuanYi Micro Hei:bold-11",
        "sans:bold-11", "sans-11"
    };
    for (const char* pat : kBoldPatterns)
    {
        XftFont* f = ::XftFontOpenName (m_dpy, m_screen, pat);
        if (f) { m_fontBold = f; break; }
    }
    if (!m_fontBold)
        m_fontBold = m_font;

    // 拍号方块宽：按实际字体实测最长的那种（"12/16"）。绘制与点击命中都用它 ——
    // 两处各量一遍、或一处写死常数，迟早会对不上（点偏一点点就打不开面板）。
    {
        const char* probe = "12/16";
        XGlyphInfo ext {};
        ::XftTextExtentsUtf8 (m_dpy, m_fontSmall,
                              reinterpret_cast<const FcChar8*> (probe),
                              static_cast<int> (std::strlen (probe)), &ext);
        m_tsBoxW = std::max (26, ext.xOff + 10);
    }

    // 离屏缓冲
    m_pixmap = ::XCreatePixmap (m_dpy, m_win,
                                static_cast<unsigned> (m_w),
                                static_cast<unsigned> (m_h),
                                static_cast<unsigned> (DefaultDepth (m_dpy, m_screen)));
    m_xftDraw = ::XftDrawCreate (m_dpy, m_pixmap, vis, cmap);

    setupDnd ();

    ::XMapWindow (m_dpy, m_win);
    ::XFlush (m_dpy);

    // 后台线程：事件 + 定时重绘
    m_stopThread = false;
    if (::pthread_create (&m_thread, nullptr, &X11View::threadEntry, this) == 0)
        m_threadRunning = true;

    return true;
}

void X11View::destroy ()
{
    if (!m_dpy)
        return;

    if (m_threadRunning)
    {
        m_stopThread = true;
        ::pthread_join (m_thread, nullptr);
        m_threadRunning = false;
        m_thread = 0;
    }

    ::XLockDisplay (m_dpy);

    if (m_xftDraw) { ::XftDrawDestroy (m_xftDraw); m_xftDraw = nullptr; }
    if (m_pixmap)  { ::XFreePixmap (m_dpy, m_pixmap); m_pixmap = 0; }

    for (XftColor& c : m_xftCol)
        ::XftColorFree (m_dpy, DefaultVisual (m_dpy, m_screen),
                        DefaultColormap (m_dpy, m_screen), &c);
    m_xftCol.clear ();

    // 字体打不开时会回退成同一个指针，关闭前必须先排除别名，否则重复释放
    XftFont* fSmall = (m_fontSmall == m_font) ? nullptr : m_fontSmall;
    XftFont* fBold  = (m_fontBold == m_font || m_fontBold == m_fontSmall) ? nullptr : m_fontBold;
    if (m_font) ::XftFontClose (m_dpy, m_font);
    if (fSmall) ::XftFontClose (m_dpy, fSmall);
    if (fBold)  ::XftFontClose (m_dpy, fBold);
    m_font = m_fontSmall = m_fontBold = nullptr;

    if (m_gc)  { ::XFreeGC (m_dpy, m_gc); m_gc = nullptr; }
    if (m_win) { ::XDestroyWindow (m_dpy, m_win); m_win = 0; }

    ::XFlush (m_dpy);
    ::XUnlockDisplay (m_dpy);

    ::XCloseDisplay (m_dpy);
    m_dpy = nullptr;
}

void X11View::resize (int w, int h)
{
    if (!m_dpy || !m_win || w <= 0 || h <= 0)
        return;

    // 与 create() 一致地钳到 [min, max]：宿主/用户把窗口拖到 0 或荒唐尺寸时，
    // 布局按下限算（多余部分被裁），总比控件叠在一起好。
    if (w < kPanelWMin) w = kPanelWMin;
    if (h < kPanelHMin) h = kPanelHMin;
    if (w > kPanelWMax) w = kPanelWMax;
    if (h > kPanelHMax) h = kPanelHMax;

    ::XLockDisplay (m_dpy);
    m_w = w;
    m_h = h;
    layoutAll ();
    ::XResizeWindow (m_dpy, m_win, static_cast<unsigned> (w), static_cast<unsigned> (h));

    if (m_pixmap)
        ::XFreePixmap (m_dpy, m_pixmap);
    m_pixmap = ::XCreatePixmap (m_dpy, m_win, static_cast<unsigned> (w),
                                static_cast<unsigned> (h),
                                static_cast<unsigned> (DefaultDepth (m_dpy, m_screen)));
    if (m_xftDraw)
        ::XftDrawChange (m_xftDraw, m_pixmap);

    m_dirty = true;
    ::XFlush (m_dpy);
    ::XUnlockDisplay (m_dpy);
}

//------------------------------------------------------------------------------
// 布局：按【当前窗口尺寸】重算所有控件矩形
//
// 与 Windows 端 layoutChildren() 是同一套几何（一一对应，便于对照维护）：
//   · 宽度方向：多数控件靠左固定；右侧那几个（打开音频 / 回到播放头 / 归零 /
//     音量百分比 / 支持的格式）挂在「右边界 - 10」上，中间留白自动分配
//     → 面板变宽时【波形区跟着变宽】。
//   · 高度方向：波形区吃掉上方全部余量，底部那一段（时间 / 缩放 / 网格 / BPM /
//     音量 / 文件 / 状态 / 署名）保持固定高度并贴着面板底部。
//   ⚠️ 底部区块里所有控件的 y 都写成「bottomTop + 偏移」，不能写绝对值 ——
//      面板一旦被拉高，绝对值就飞了。
//   ⚠️ 面板被宿主强行缩到比下限还小时，按【下限尺寸】排布（多余部分被裁）。
//   下面括号里的数字 = 340×384 下算出来的结果，与旧版固定布局逐点吻合。
//------------------------------------------------------------------------------
void X11View::layoutAll ()
{
    const int pw  = std::max (m_w, kPanelWMin);
    const int ph  = std::max (m_h, kPanelHMin);
    const int pad = 10;
    const int bottomTop = ph - 226;          // 384-226 = 158

    // ---- 波形区：宽吃掉左右各 10 外的全部，高吃掉上下之间的一切 ----
    kWaveX = pad;                            // 10
    kWaveY = 34;
    kWaveW = std::max (320, pw - pad * 2);   // 320
    kWaveH = std::max (118, bottomTop - 34 - 6);   // 118

    // ---- 顶栏（右对齐）----
    rOpenBtn = Rect { pw - pad - 90, 6, 90, 24 };                    // 240
    rHelpBtn = Rect { pw - pad - 90 - 6 - 62, 6, 62, 24 };           // 172
    rUpdateBtn = Rect { pw - pad - 90 - 6 - 62 - 6 - 46, 6, 46, 24 };  // 120

    // ---- 时间 / 缩放 / 回到播放头 ----
    rTime    = Rect { 10, bottomTop, 92, 18 };                       // 158
    rZoomOut = Rect { 104, bottomTop - 3, 38, 22 };                  // 155
    rZoomIn  = Rect { 144, bottomTop - 3, 38, 22 };
    rZoomFit = Rect { 184, bottomTop - 3, 38, 22 };
    rBack    = Rect { pw - pad - 80, bottomTop - 3, 80, 22 };        // 250（旧版 224）

    // ---- 网格 / 小节号 / 偏移（+ 归零）----
    rGridChk = Rect { 10, bottomTop + 24, 62, 20 };                  // 182
    rNumChk  = Rect { 74, bottomTop + 24, 72, 20 };
    const int zeroW = 56;
    const int zeroX = pw - pad - zeroW;
    rOffsetZero = Rect { zeroX, bottomTop + 24, zeroW, 20 };         // 274
    rOffset = Rect { 150, bottomTop + 24, zeroX - 4 - 150, 18 };     // 150..270

    rHint = Rect { 10, bottomTop + 46, pw - pad * 2, 18 };           // 204

    // ---- 速度 / 拍号 ----
    rBpmBox  = Rect { 46, bottomTop + 68, 44, 22 };                  // 226
    rBpmUp   = Rect { 91, bottomTop + 68, 18, 11 };
    rBpmDown = Rect { 91, bottomTop + 79, 18, 11 };                  // 237
    rTimeSig = Rect { 150, bottomTop + 66, 70, 22 };                 // 224
    rSrc     = Rect { 228, bottomTop + 68, pw - pad - 228, 18 };     // 228..330

    // ---- 音量 ----
    const int volLabelX = pw - pad - 52;
    rVolLabel = Rect { volLabelX, bottomTop + 96, 52, 18 };          // 278（旧版 238）
    rVolume   = Rect { 46, bottomTop + 94, volLabelX - 6 - 46, 24 }; // 46..272

    // ---- 文件名 / 状态 / 支持格式 ----
    rFile   = Rect { 10, bottomTop + 122, pw - pad * 2, 18 };        // 280
    rStatus = Rect { 10, bottomTop + 142, 130, 18 };                 // 300
    rFmt    = Rect { 140, bottomTop + 142, pw - pad - 140, 18 };     // 140..330

    // ---- 页脚署名（贴面板底）----
    rBrand = Rect { 10, ph - 26, pw - pad * 2, 18 };                 // 358
}

//------------------------------------------------------------------------------
// 后台线程：事件 + 重绘
//------------------------------------------------------------------------------
void* X11View::threadEntry (void* self)
{
    static_cast<X11View*> (self)->runLoop ();
    return nullptr;
}

void X11View::runLoop ()
{
    double lastPaint = 0.0;
    const double loopStart = nowSec ();

    while (!m_stopThread)
    {
        pumpUpdateSignal ();
        if (!m_upAutoChecked && nowSec () - loopStart > 2.0)
        {
            m_upAutoChecked = true;
            startUpdateCheck (true);
        }
        bool needsPaint = false;

        ::XLockDisplay (m_dpy);

        while (m_dpy && ::XPending (m_dpy) > 0)
        {
            XEvent ev {};
            ::XNextEvent (m_dpy, &ev);
            needsPaint = true;

            switch (ev.type)
            {
                case Expose:
                    m_dirty = true;
                    break;
                case ConfigureNotify:
                    if (ev.xconfigure.width != m_w || ev.xconfigure.height != m_h)
                    {
                        // 此处已持有 X 锁，不能调 resize()（它会再加锁 → 死锁），就地处理
                        m_w = ev.xconfigure.width;
                        m_h = ev.xconfigure.height;
                        if (m_w < kPanelWMin) m_w = kPanelWMin;
                        if (m_h < kPanelHMin) m_h = kPanelHMin;
                        if (m_w > kPanelWMax) m_w = kPanelWMax;
                        if (m_h > kPanelHMax) m_h = kPanelHMax;
                        layoutAll ();   // 控件矩形随窗口尺寸重算
                        if (m_pixmap)
                            ::XFreePixmap (m_dpy, m_pixmap);
                        m_pixmap = ::XCreatePixmap (m_dpy, m_win,
                                                    static_cast<unsigned> (m_w),
                                                    static_cast<unsigned> (m_h),
                                                    static_cast<unsigned> (DefaultDepth (m_dpy, m_screen)));
                        if (m_xftDraw)
                            ::XftDrawChange (m_xftDraw, m_pixmap);
                        m_dirty = true;
                    }
                    break;
                case ButtonPress:
                    // X11 的滚轮就是 Button4 / Button5；横向滚轮（触控板左右滑、
                    // 部分鼠标的横滚轮）是 Button6 / Button7。
                    // ⚠️ `X.h` 只定义 `Button1`~`Button5`（没有 Button6/Button7 这两个宏，
                    //    写了会直接编译失败）→ 横向的只能用字面量 6 / 7。
                    if (ev.xbutton.button == Button4)
                        onScroll (ev.xbutton.x, ev.xbutton.y,  1, ev.xbutton.state);
                    else if (ev.xbutton.button == Button5)
                        onScroll (ev.xbutton.x, ev.xbutton.y, -1, ev.xbutton.state);
                    else if (ev.xbutton.button == 6)
                        onScroll (ev.xbutton.x, ev.xbutton.y, -1, ev.xbutton.state, true);
                    else if (ev.xbutton.button == 7)
                        onScroll (ev.xbutton.x, ev.xbutton.y,  1, ev.xbutton.state, true);
                    else
                        onButtonPress (ev.xbutton.x, ev.xbutton.y, ev.xbutton.state);
                    break;
                case ButtonRelease:
                    onButtonRelease (ev.xbutton.x, ev.xbutton.y, ev.xbutton.state);
                    break;
                case MotionNotify:
                    onMotion (ev.xmotion.x, ev.xmotion.y, ev.xmotion.state);
                    break;
                case KeyPress:
                {
                    const KeySym ks = ::XLookupKeysym (&ev.xkey, 0);
                    if (ks == XK_Escape && m_browserOpen)
                    {
                        m_browserOpen = false;
                        m_dirty = true;
                    }
                    break;
                }
                case ClientMessage:
                    if (ev.xclient.message_type == m_aXdndEnter ||
                        ev.xclient.message_type == m_aXdndPosition ||
                        ev.xclient.message_type == m_aXdndDrop ||
                        ev.xclient.message_type == m_aXdndLeave)
                        handleDndClientMessage (ev.xclient);
                    break;
                case SelectionNotify:
                    handleSelectionNotify (ev.xselection);
                    break;
                default:
                    break;
            }
        }

        ::XUnlockDisplay (m_dpy);

        // 正在播放时固定帧率刷新播放头
        const double t = nowSec ();

        // ---- 「点完『回到播放头』仍然错位」= 跟随本身失效 ----
        // 正常点一下就对齐了。若 3 秒内又错位，说明有某个跟随条件持续为假 ——
        // 徽标文案升级为「建议重启插件」，并记一条日志（带冷却）。
        // 判据与波形区徽标一致。放在 XUnlockDisplay 之后：写文件不涉及 X 锁。
        {
            const double audioNow = m_posSec;
            const double durNow   = m_durSec;
            const double offNow   = m_backend
                                        ? static_cast<double> (m_backend->offsetSec ())
                                        : 0.0;
            const double diffNow  = audioNow - (m_tl.playheadSec + offNow);
            const bool diverging =
                m_backend && m_tl.playing && m_tl.playheadValid && durNow > 0.60
                && audioNow > 0.30 && audioNow < durNow - 0.30
                && std::fabs (diffNow) > kDivergenceWarnSec;

            if (diverging && (t - m_lastBackAt) < kFollowFailWindowSec)
            {
                m_followFail = true;
                if ((t - m_followFailLoggedAt) > kFollowFailLogGapSec)
                {
                    m_followFailLoggedAt = t;
                    ap::crashLog ("跟随可能已失效：点「回到播放头」后 %.1f 秒仍错位 %.2f 秒"
                                  "（音频 %.3f / 谱面 %.3f + 偏移 %.3f）",
                                  t - m_lastBackAt, std::fabs (diffNow),
                                  audioNow, m_tl.playheadSec, offNow);
                }
            }
            else
            {
                m_followFail = false;
            }
        }

        // ---- 视野自动跟随：宿主播放时，波形视野自动滚到谱面播放头 ----
        // ⭐ 先区分「播放头自己在走」和「宿主把它挪走了」：前者画面只许顺滑滚，
        //    后者画面该跟过去。本循环约 30Hz，正常前进每帧只有几十毫秒；超过
        //    kHostJumpSec 就是宿主跳变（点小节 / 循环回卷 / 拖播放头）。
        //    本端过去完全没有这段 —— 用户实测「回到播放头后播放头直接跑到画面外」。
        bool hostJumped = false;
        if (m_tl.playheadValid)
        {
            if (m_hasPrevPlayhead &&
                std::fabs (m_tl.playheadSec - m_prevPlayheadSec) > kHostJumpSec)
                hostJumped = true;
            m_prevPlayheadSec = m_tl.playheadSec;
            m_hasPrevPlayhead = true;
        }

        // 用户停止手动操作超时后自动恢复跟随（播放 / 暂停都生效）。
        recoverAutoFollow (t);

        // ⭐ 宿主自己跳的（点小节 / 循环回卷 / 拖播放头）就算停在【暂停】状态也要
        //    把画面带过去 —— 扒谱就是在暂停下一个小节一个小节点的。以前这里写死了
        //    `m_tl.playing`，于是暂停时换位置画面纹丝不动。自然播放推进
        //    （allowJump=false）时仍然只许顺滑滚，绝不抢用户的视野。
        if (m_backend && m_tl.playheadValid && (m_tl.playing || hostJumped))
        {
            const double audioT = m_tl.playheadSec + m_backend->offsetSec ();
            if (followPlayheadTo (audioT, hostJumped))
                m_dirty = true;      // 视野动了才重绘，不动就别白画
        }

        // ---- 视野状态回存：关掉编辑器再打开要回到同一段视野 ----
        // ⭐ 集中在这里比对是刻意的：视野的改动入口很多（滚轮 / 拖动 / 缩放 /
        //    全览 / 回到播放头 / 自动跟随），逐个入口去写必然漏一个（见铁律 9）。
        // ⚠️ 必须在 XUnlockDisplay 之后调用 —— setViewState 会拿后端的小锁，
        //    不要在持有 X 显示锁时再去拿别的锁（本端对锁序历来敏感）。
        if (m_backend && m_backend->hasAudio () && m_viewSpan > 0.0
            && (std::fabs (m_viewStart - m_pushedViewStart) > 1e-6
             || std::fabs (m_viewSpan - m_pushedViewSpan) > 1e-6))
        {
            m_pushedViewStart = m_viewStart;
            m_pushedViewSpan  = m_viewSpan;
            m_backend->setViewState (m_viewStart, m_viewSpan);
        }

        if (m_backend && m_backend->hasAudio () && m_tl.playing)
        {
            if (t - lastPaint > 1.0 / 30.0)
            {
                m_dirty = true;
                lastPaint = t;
            }
        }

        if ((needsPaint || m_dirty) && !m_stopThread)
        {
            ::XLockDisplay (m_dpy);
            if (m_dirty)
            {
                refreshCache ();
                paint ();
                m_dirty = false;
            }
            ::XUnlockDisplay (m_dpy);
        }

        ::usleep (8000);   // 8ms：够 30~60Hz，又不空转
    }
}

//------------------------------------------------------------------------------
// 绘制辅助
//------------------------------------------------------------------------------
void X11View::fillRect (Drawable d, const Rect& r, unsigned long pixel)
{
    ::XSetForeground (m_dpy, m_gc, pixel);
    ::XFillRectangle (m_dpy, d, m_gc, r.x, r.y,
                      static_cast<unsigned> (r.w), static_cast<unsigned> (r.h));
}

void X11View::frameRect (Drawable d, const Rect& r, unsigned long pixel)
{
    ::XSetForeground (m_dpy, m_gc, pixel);
    ::XDrawRectangle (m_dpy, d, m_gc, r.x, r.y,
                      static_cast<unsigned> (r.w - 1), static_cast<unsigned> (r.h - 1));
}

void X11View::drawText (XftDraw* xd, int x, int baseline, const char* utf8,
                        XftColor* color, XftFont* font)
{
    if (!utf8 || !*utf8)
        return;
    ::XftDrawStringUtf8 (xd, color, font ? font : m_font, x, baseline,
                         reinterpret_cast<const FcChar8*> (utf8),
                         static_cast<int> (std::strlen (utf8)));
}

void X11View::drawTextCentered (XftDraw* xd, const Rect& r, const char* utf8,
                                XftColor* color, XftFont* font)
{
    XftFont* f = font ? font : m_font;
    XGlyphInfo gi {};
    ::XftTextExtentsUtf8 (m_dpy, f, reinterpret_cast<const FcChar8*> (utf8),
                          static_cast<int> (std::strlen (utf8)), &gi);
    const int x = r.x + (r.w - gi.xOff) / 2;
    const int baseline = r.y + (r.h + f->ascent - f->descent) / 2;
    drawText (xd, x, baseline, utf8, color, f);
}

void X11View::button (XftDraw* xd, const Rect& r, const char* label, int id)
{
    const bool down = (m_pressedId == id);
    const bool hot = (m_hotId == id);
    fillRect (m_pixmap, r, down ? px (CBtnDown) : (hot ? px (CBtnHot) : px (CBtnFace)));
    frameRect (m_pixmap, r, px (CBtnEdge));
    drawTextCentered (xd, r, label, xc (CText), m_fontSmall);
}

void X11View::checkbox (XftDraw* xd, const Rect& r, const char* label, bool on, int id)
{
    const Rect box = { r.x, r.y + (r.h - 12) / 2, 12, 12 };
    fillRect (m_pixmap, box, px (CWhite));
    frameRect (m_pixmap, box, (m_hotId == id) ? px (CCheckOn) : px (CBtnEdge));
    if (on)
    {
        // 打勾：两段线
        ::XSetForeground (m_dpy, m_gc, px (CCheckOn));
        ::XSetLineAttributes (m_dpy, m_gc, 2, LineSolid, CapRound, JoinRound);
        ::XDrawLine (m_dpy, m_pixmap, m_gc, box.x + 2, box.y + 6, box.x + 5, box.y + 9);
        ::XDrawLine (m_dpy, m_pixmap, m_gc, box.x + 5, box.y + 9, box.x + 10, box.y + 3);
        ::XSetLineAttributes (m_dpy, m_gc, 1, LineSolid, CapButt, JoinMiter);
    }
    drawText (xd, box.x + 16, r.y + r.h - 4, label, xc (CText), m_fontSmall);
}

//------------------------------------------------------------------------------
// 坐标换算
//------------------------------------------------------------------------------
double X11View::xToSec (int x) const
{
    return m_viewStart + (static_cast<double> (x - kWaveX) / kWaveW) * m_viewSpan;
}

int X11View::secToX (double sec) const
{
    if (m_viewSpan <= 0.0)
        return kWaveX;
    return kWaveX + static_cast<int> ((sec - m_viewStart) / m_viewSpan * kWaveW);
}

//------------------------------------------------------------------------------
// 缓存后端状态（每帧一次，避免重复跨接口调用）
//------------------------------------------------------------------------------
void X11View::refreshCache ()
{
    if (!m_backend)
        return;

    m_posSec = m_backend->positionSec ();
    m_durSec = m_backend->durationSec ();
    m_tl = m_backend->hostTimeline ();

    m_timeText = formatTime (m_posSec) + " / " + formatTime (m_durSec);

    char buf[512];
    std::snprintf (buf, sizeof buf, "偏移 %+.2f 秒", m_backend->offsetSec ());
    m_offsetText = buf;

    std::snprintf (buf, sizeof buf, "%d %%",
                   static_cast<int> (m_backend->volume () * 100.0f + 0.5f));
    m_volText = buf;

    if (m_backend->gridBPM () > 0.0f)
        m_srcText = "手动";
    else if (m_tl.tempoValid)
        m_srcText = "谱面速度";
    else
        m_srcText = "默认 120";

    const std::string path = m_backend->currentPath ();
    if (!path.empty ())
    {
        const size_t slash = path.find_last_of ('/');
        const std::string name = (slash == std::string::npos) ? path : path.substr (slash + 1);
        m_fileText = "已载入：" + name;
    }
    else
    {
        m_fileText = "未载入音频";
    }

    if (!m_backend->hasAudio ())
        m_statusText = "○ 未载入";
    else
        m_statusText = m_tl.playing ? "● 跟随宿主播放" : "○ 宿主已暂停";

    m_errText = m_backend->lastError ();
}

//------------------------------------------------------------------------------
// 主绘制
//------------------------------------------------------------------------------
void X11View::paint ()
{
    if (!m_dpy || !m_pixmap)
        return;

    fillRect (m_pixmap, Rect { 0, 0, m_w, m_h }, px (CBg));

    if (m_browserOpen)
    {
        drawBrowser (m_xftDraw);
    }
    else
    {
        drawWaveArea (m_xftDraw);
        drawControls (m_xftDraw);
    }

    // 使用指南画在最上层：整个界面都在离屏 pixmap 上，直接再盖一层即可。
    if (m_helpVisible)
        drawHelp (m_xftDraw);

    // 拍号设置弹层比指南更靠上（打开它时已把指南关掉，见 openTimeSigPopup；
    // 顺序固定成「最后画 = 最上层」，不依赖任何 z 序 —— 铁律 15）。
    if (m_tsPopupVisible)
        paintTimeSigPopup (m_xftDraw);
    if (m_upPopupVisible)
        paintUpdatePopup (m_xftDraw);

    ::XCopyArea (m_dpy, m_pixmap, m_win, m_gc, 0, 0,
                 static_cast<unsigned> (m_w), static_cast<unsigned> (m_h), 0, 0);
    ::XFlush (m_dpy);
}

//------------------------------------------------------------------------------
void X11View::drawWaveArea (XftDraw* xd)
{
    // 整块区域 = 顶部拍号条 + 下方波形区。拍号条是从区域【内部】让出来的：
    // 区域矩形（含命中判定用的 kWaveY/kWaveH）不变，波形内容从 waveTop 起画。
    const Rect full { kWaveX, kWaveY, kWaveW, kWaveH };
    fillRect (m_pixmap, full, px (CWaveBg));

    const int waveTop = kWaveY + kTsStripH;
    const int waveBot = kWaveY + kWaveH;
    const int waveH   = waveBot - waveTop;

    if (!m_backend)
        return;

    if (!m_backend->hasAudio ())
    {
        drawTextCentered (xd, Rect { kWaveX, waveTop, kWaveW, waveH },
                          "把音频文件拖到这里，或点右上角「打开音频」",
                          xc (CTextDim), m_font);
        return;
    }

    // ---- 波形 ----
    std::vector<float> peaks;
    m_backend->waveformPeaks (peaks, kWaveW, m_viewStart, m_viewStart + m_viewSpan);

    if (!peaks.empty ())
    {
        ::XSetForeground (m_dpy, m_gc, px (CWaveLine));
        const int mid = waveTop + waveH / 2;
        const int n = static_cast<int> (peaks.size ());
        for (int i = 0; i < n && i < kWaveW; ++i)
        {
            float p = peaks[static_cast<size_t> (i)];
            if (p < 0.0f) p = 0.0f;
            if (p > 1.0f) p = 1.0f;
            const int half = static_cast<int> (p * (waveH / 2 - 2));
            const int x = kWaveX + i;
            ::XDrawLine (m_dpy, m_pixmap, m_gc, x, mid - half, x, mid + half + 1);
        }
    }

    const float offset = m_backend->offsetSec ();

    // ---- 小节网格 ----
    // ⚠️ 小节长度【逐小节算】：谱子里有拍号变化时，从变化点起每小节的长度就不一样
    //    了（4/4 = 2 秒，转 3/4 之后 = 1.5 秒）。用全曲统一的 barSec 铺线，变化点
    //    之后的小节线会全部错位。推进算法 = gui.h 的 ap::buildBars()，三端共用
    //    同一份（别在这里另写一套 —— 铁律 9）。
    std::vector<ap::BarMark> bars;
    rebuildBars (bars);

    if (m_showGrid && !bars.empty ())
    {
        ::XSetLineAttributes (m_dpy, m_gc, 1, LineSolid, CapButt, JoinMiter);

        const double pxPerSec = (m_viewSpan > 0.0)
                                    ? static_cast<double> (kWaveW) / m_viewSpan : 0.0;
        const double view1 = m_viewStart + m_viewSpan;

        for (const ap::BarMark& m : bars)
        {
            // 拍线（虚线）：太密就不画，只留小节线，免得糊成一片
            if (m.beatSec * pxPerSec >= 5.0)
            {
                for (int q = 1; q < m.beats; ++q)
                {
                    const double t = m.startSec + q * m.beatSec;
                    if (t < m_viewStart || t > view1)
                        continue;
                    const int x = secToX (t);
                    if (x < kWaveX || x > kWaveX + kWaveW)
                        continue;
                    ::XSetForeground (m_dpy, m_gc, px (CBeatLine));
                    ::XDrawLine (m_dpy, m_pixmap, m_gc, x, waveTop, x, waveBot);
                }
            }

            // 小节线（实线）
            if (m.startSec < m_viewStart || m.startSec > view1)
                continue;
            const int x = secToX (m.startSec);
            if (x < kWaveX || x > kWaveX + kWaveW)
                continue;
            ::XSetForeground (m_dpy, m_gc, px (CBarLine));
            ::XDrawLine (m_dpy, m_pixmap, m_gc, x, waveTop, x, waveBot);
        }
    }

    // 小节号：独立开关，不依赖网格线。
    // ⚠️ 小节宽度可变后「每隔 N 个标一个」的固定步长不再适用 —— 改成「与上一个
    //    标注至少隔开 42px 才标」，宽窄自动适应。
    if (m_showNumbers && !bars.empty ())
    {
        const double view1 = m_viewStart + m_viewSpan;
        int lastLabelX = -1000000;
        for (const ap::BarMark& m : bars)
        {
            if (m.startSec < m_viewStart || m.startSec > view1)
                continue;
            const int x = secToX (m.startSec);
            if (x < kWaveX - 20 || x > kWaveX + kWaveW)
                continue;
            if (x - lastLabelX < 42)
                continue;
            lastLabelX = x;
            char buf[32];
            std::snprintf (buf, sizeof buf, "%d", m.bar);
            drawText (xd, x + 2, waveTop + 12, buf, xc (CNumText), m_fontSmall);
        }
    }

    // ---- 顶部拍号条 ----
    drawTimeSigStrip (tsStripBoxes ());

    // ---- 谱面播放头（绿）----
    if (m_tl.playheadValid)
    {
        const int x = secToX (m_tl.playheadSec + offset);
        if (x >= kWaveX && x <= kWaveX + kWaveW)
        {
            ::XSetForeground (m_dpy, m_gc, px (CScoreHead));
            ::XSetLineAttributes (m_dpy, m_gc, 2, LineSolid, CapButt, JoinMiter);
            ::XDrawLine (m_dpy, m_pixmap, m_gc, x, waveTop, x, waveBot);
            ::XSetLineAttributes (m_dpy, m_gc, 1, LineSolid, CapButt, JoinMiter);
        }
    }

    // ---- 音频播放头（红）----
    {
        const int x = secToX (m_posSec);
        if (x >= kWaveX && x <= kWaveX + kWaveW)
        {
            ::XSetForeground (m_dpy, m_gc, px (CAudioHead));
            ::XSetLineAttributes (m_dpy, m_gc, 2, LineSolid, CapButt, JoinMiter);
            ::XDrawLine (m_dpy, m_pixmap, m_gc, x, waveTop, x, waveBot);
            ::XSetLineAttributes (m_dpy, m_gc, 1, LineSolid, CapButt, JoinMiter);
        }
    }

    // ---- 正偏移：左侧橙色阴影 = 被跳过的前奏 ----
    if (offset > m_viewStart)
    {
        const int x = secToX (offset);
        if (x > kWaveX)
        {
            const int right = std::min (x, kWaveX + kWaveW);
            const Rect sh { kWaveX, waveTop, right - kWaveX, waveH };
            fillRect (m_pixmap, sh, px (COffsetSh));
        }
    }

    // ---- 分家检测徽标 ----
    // 只在「播放中、且不在首尾过渡区」判定：
    //   · 起播头 0.3 秒音频还在追，差值天然偏大 → 不算；
    //   · 音频比乐谱短时尾端必然拉开 → 不算（那不是 bug）。
    // 命中就亮一个红底徽标，把「用户肉眼看不出来的分家」变成一句明确指令。
    {
        const bool mid = (m_posSec > 0.30 && m_durSec > 0.60 && m_posSec < m_durSec - 0.30);
        if (m_tl.playing && m_tl.playheadValid && mid)
        {
            const double diff = m_posSec - (m_tl.playheadSec + offset);
            if (std::fabs (diff) > kDivergenceWarnSec)
            {
                // 刚点过「回到播放头」却还是错位 → 不是一次性偏差，而是跟随失效，
                // 此时再点按钮也没用，直接告诉用户重启插件（渲染循环里已记日志）。
                char warn[128];
                if (m_followFail)
                    std::snprintf (warn, sizeof warn,
                                   "跟随可能已失效 · 建议重启插件（错位 %.2f 秒）",
                                   std::fabs (diff));
                else
                    std::snprintf (warn, sizeof warn,
                                   "与谱面错位 %.2f 秒 · 点「回到播放头」",
                                   std::fabs (diff));

                XGlyphInfo ext {};
                ::XftTextExtentsUtf8 (m_dpy, m_fontSmall,
                                      reinterpret_cast<const FcChar8*> (warn),
                                      static_cast<int> (std::strlen (warn)), &ext);

                const int th = m_fontSmall->ascent + m_fontSmall->descent;
                const int bw = ext.xOff + 10;
                const int bh = th + 6;
                int bx = kWaveX + kWaveW - bw - 4;
                if (bx < kWaveX + 2)
                    bx = kWaveX + 2;

                const Rect box { bx, waveTop + 3, bw, bh };
                fillRect (m_pixmap, box, px (CAudioHead));
                drawText (xd, box.x + 5, box.y + 3 + m_fontSmall->ascent,
                          warn, xc (CWhite), m_fontSmall);
            }
        }
    }
}

//------------------------------------------------------------------------------
void X11View::drawControls (XftDraw* xd)
{
    button (xd, rOpenBtn, "打开音频", ID_OPEN);
    // 「？帮助」：唤出使用指南覆盖层。有用户反馈不知道怎么用，
    // 说明书必须能在界面上直接点开，不能只躺在安装目录的 readme 里。
    button (xd, rHelpBtn, "？帮助", ID_HELP);
    button (xd, rUpdateBtn, m_upHasNew ? "● 更新" : "更新", ID_UPDATE);

    drawText (xd, rTime.x, rTime.y + 14, m_timeText.c_str (), xc (CText), m_fontSmall);

    button (xd, rZoomOut, "缩小", ID_ZOOM_OUT);
    button (xd, rZoomIn,  "放大", ID_ZOOM_IN);
    button (xd, rZoomFit, "全览", ID_ZOOM_FIT);
    // 原名「回到谱面」→「回到播放头」：用户想干的是「把我送回播放位置」，
    // 新名字直说结果，不必先理解「谱面」和「音频」的关系。
    button (xd, rBack,    "回到播放头", ID_BACK);

    checkbox (xd, rGridChk, "网格",   m_showGrid,    ID_GRID);
    checkbox (xd, rNumChk,  "小节号", m_showNumbers, ID_NUM);

    drawText (xd, rOffset.x, rOffset.y + 14, m_offsetText.c_str (), xc (CText), m_fontSmall);

    // 「归零」：把起始偏移一键清零。
    // 为什么要它：改偏移的唯一入口是「Ctrl/Alt + 在波形上拖动」，一旦手滑拖到很大
    // 的值（或只想回到初始状态），就只能反向拖回去 —— 可能要拖好几个屏。
    // 用户实测明确提出「没有偏移归零的方式」，这里补上。三端同名同位置。
    button (xd, rOffsetZero, "归零", ID_OFFSET_ZERO);

    drawText (xd, rHint.x, rHint.y + 14,
              "拖动=平移视图　Ctrl/Alt拖动=改偏移　滚轮=平移　Ctrl/Alt滚轮=缩放　「全览」=整首",
              xc (CTextDim), m_fontSmall);

    // BPM
    {
        float bpm = m_backend ? m_backend->gridBPM () : 0.0f;
        if (bpm <= 0.0f && m_tl.tempoValid) bpm = m_tl.bpm;
        if (bpm <= 0.0f) bpm = 120.0f;

        fillRect (m_pixmap, rBpmBox, px (CWhite));
        frameRect (m_pixmap, rBpmBox, px (CBtnEdge));
        char buf[32];
        std::snprintf (buf, sizeof buf, "%d", static_cast<int> (bpm + 0.5f));
        drawTextCentered (xd, rBpmBox, buf, xc (CText), m_font);

        button (xd, rBpmUp,   "▲", ID_BPM_UP);
        button (xd, rBpmDown, "▼", ID_BPM_DOWN);

        drawText (xd, rBpmBox.x - 36, rBpmBox.y + 16, "BPM", xc (CTextDim), m_fontSmall);
    }

    button (xd, rTimeSig, kTimeSigs[m_timeSigIndex].label, ID_TIMESIG);
    drawText (xd, rSrc.x, rSrc.y + 14, m_srcText.c_str (), xc (CTextDim), m_fontSmall);

    // 音量滑块
    {
        const int trackY = rVolume.y + rVolume.h / 2;
        ::XSetForeground (m_dpy, m_gc, px (CBtnEdge));
        ::XDrawLine (m_dpy, m_pixmap, m_gc, rVolume.x, trackY,
                     rVolume.x + rVolume.w - 1, trackY);

        const float v = m_backend ? m_backend->volume () : 1.0f;
        const int knobX = rVolume.x + static_cast<int> (v * (rVolume.w - 1));
        const Rect knob { knobX - 5, rVolume.y + 4, 10, rVolume.h - 8 };
        fillRect (m_pixmap, knob, px (CCheckOn));

        drawText (xd, rVolume.x - 36, rVolume.y + 16, "音量", xc (CTextDim), m_fontSmall);
        drawText (xd, rVolLabel.x, rVolLabel.y + 14, m_volText.c_str (), xc (CText), m_fontSmall);
    }

    drawText (xd, rFile.x, rFile.y + 14, m_fileText.c_str (), xc (CText), m_fontSmall);
    drawText (xd, rStatus.x, rStatus.y + 14, m_statusText.c_str (), xc (CText), m_fontSmall);
    drawText (xd, rFmt.x, rFmt.y + 14,
              "支持 MP3/WAV/FLAC/OGG",
              xc (CTextDim), m_fontSmall);

    if (!m_errText.empty ())
        drawText (xd, rStatus.x, rStatus.y + 14 - 0, m_errText.c_str (), xc (CBiliPink), m_fontSmall);

    drawText (xd, rBrand.x, rBrand.y + 14,
              "♪ B 站「大伟鼓谱」· 欢迎关注，鼓谱 / 教学 / 伴奏持续更新",
              xc (CBiliPink), m_fontSmall);
}

//------------------------------------------------------------------------------
// 使用指南覆盖层
//
// 面板只有 340x384，完整说明书塞不进常驻布局（挤掉的会是波形区）。所以做成
// 「？帮助」唤出的覆盖层：铺满整块面板、点任意处关闭。
//
// 实现比 Windows 端简单：整个界面本来就画在离屏 pixmap 上，所以在 paint() 的
// 最后再盖一层就行，不需要独立子窗口。
//
// 配色跟随本端主题 —— Linux 面板是浅色的（与 macOS / Windows 的深色面板不同），
// 所以这里用白底深字；照搬另外两端的深底浅字会在浅色面板上格格不入。
//------------------------------------------------------------------------------
void X11View::drawHelp (XftDraw* xd)
{
    // 行首 "#" = 小标题。
    //
    // 排序 = 【实际操作顺序】：装音频 → 填速度 → 对拍子 → 波形区手势 →
    // 出问题怎么办 → 免费/求关注。只讲「怎么点、怎么拖」，不讲原理。
    // ⚠️ 快捷键必须与本端真实实现一致 —— 本端【没有双击全览】（X11 侧只处理
    //    Button4/5 滚轮，没有双击判定），所以只能写「点『全览』按钮」。
    //    mac 端是 ⌘/⌥ + 触摸板手势 + 双击；Win 端是 Ctrl/Alt + 双击 —— 别照抄。
    // ⚠️ 绝不要写「红绿两线重合即对齐」：两条线本来就是重合的
    //    （音频位置 = 谱面位置 + 偏移，永远如此），重合与否跟偏移调没调对无关
    //    —— 它们只在「跟随出故障」时才分开。判断偏移有没有调好，唯一依据是
    //    【网格小节线有没有落在波形上的鼓点/第一拍】。
    static const char* kGuide[] = {
        "#1  装音频：点「打开音频」，或把音频文件直接拖进来。",
        "     支持 MP3 / WAV / FLAC / OGG。",
        "     装好后在乐谱里按空格播放。",
        "",
        "#2  填速度：先填 BPM 和拍号（如 120、4/4）。",
        "     填好了网格小节线才对得上谱子的小节；",
        "     留空 = 自动，跟着乐谱走。",
        "     谱子中途换拍号或变速时，点顶部拍号块改这一小节（选回原值即取消）。",
        "",
        "#3  对拍子：按住 Ctrl（或 Alt）在波形上左右拖网格，",
        "     把「1」那条小节线拖到音乐的第一拍上（对准波形里的",
        "     鼓点）。按住 Shift 拖 = 微调。调坏了点右边的「归零」。",
        "     音频开头被跳过的那段会画成灰色。",
        "",
        "#4  波形区：直接拖 = 平移视野；滚轮 = 平移；",
        "     Ctrl/Alt + 滚轮 = 缩放；整首全览点「全览」按钮。",
        "",
        "#5  在乐谱里点任意小节，画面会跟着跳过去（扒谱方便）。",
        "     红线=音频播到哪，绿线=乐谱播到哪，平时黏在一起；分开",
        "     了或找不到播放头，点「回到播放头」；还不行就退出宿主重开。",
        "",
        "完全免费，只为方便大家制谱、练鼓。顺手的话点一下",
        "界面底部的「大伟鼓谱」，到 B 站关注一下就是支持。",
    };
    const int n = static_cast<int> (sizeof (kGuide) / sizeof (kGuide[0]));

    // 整块面板铺白，盖住底下所有内容
    fillRect (m_pixmap, Rect { 0, 0, m_w, m_h }, px (CWhite));

    drawText (xd, 12, 8 + m_font->ascent, "使用指南", xc (CCheckOn), m_font);
    drawText (xd, 62, 10 + m_fontSmall->ascent, "（点一下关闭）",
              xc (CTextDim), m_fontSmall);

    fillRect (m_pixmap, Rect { 12, 26, m_w - 24, 1 }, px (CBtnEdge));

    // 23 行 × 15px，从 y=32 起 → 末行文字顶 362、底 ≈375，仍在面板【最小】高 384 之内
    //（面板可以拉更高，这里按最小高算才是紧的那一档）。
    // ⚠️ 文案再加长就要同步这里（或改小 lh），否则最后一行会被面板底边裁掉。
    const int lh = 15;
    int y = 32;
    for (int i = 0; i < n; ++i)
    {
        const char* line = kGuide[i];
        if (line[0] != '\0')
        {
            const bool head = (line[0] == '#');
            drawText (xd, 12, y + (head ? m_font->ascent : m_fontSmall->ascent),
                      head ? line + 1 : line,
                      head ? xc (CCheckOn) : xc (CText),
                      head ? m_font : m_fontSmall);
        }
        y += lh;
    }
}

// 显示/隐藏使用指南。关闭由 onButtonPress 负责（点任意处即关）。
void X11View::toggleHelp ()
{
    m_helpVisible = !m_helpVisible;
    m_hotId = ID_NONE;      // 关掉悬停高亮，避免残留按钮的「热」态
    m_dirty = true;
}

//------------------------------------------------------------------------------
// 拍号条 / 拍号变化
//
// 逐小节推进的算法在 gui.h 的 ap::buildBars()（三端共用同一份，铁律 9）；
// 本文件只负责「取当前视野 → 摆方块 → 画 / 命中」。
//------------------------------------------------------------------------------
void X11View::rebuildBars (std::vector<ap::BarMark>& out) const
{
    out.clear ();
    if (!m_backend || !(m_viewSpan > 0.0))
        return;

    float bpm = m_backend->gridBPM ();
    if (bpm <= 0.0f && m_tl.tempoValid) bpm = m_tl.bpm;
    if (bpm <= 0.0f) bpm = 120.0f;

    std::vector<ap::TimeSigChange> changes;
    m_backend->getTimeSigChanges (changes);
    std::vector<ap::TempoChange> bpmChanges;
    m_backend->getBpmChanges (bpmChanges);

    ap::buildBars (m_viewStart, m_viewStart + m_viewSpan,
                   static_cast<double> (m_backend->offsetSec ()),
                   60.0 / static_cast<double> (bpm),
                   m_backend->gridBeatsPerBar (),
                   m_backend->gridBeatDenominator (),
                   changes, bpmChanges, out);
}

// 拍号条上的方块布局。
// ⭐ 绘制与点击命中【共用这一份】—— 两处各算一遍迟早写歪，表现是「点不准」，
//    是最难查的那类 bug。
// 方块太挤时跳过中间那些（只保证看得清），与另外两端同一规则。
std::vector<TsStripBox> X11View::tsStripBoxes () const
{
    std::vector<TsStripBox> boxes;

    std::vector<ap::BarMark> bars;
    rebuildBars (bars);
    if (bars.empty () || kWaveW <= 0)
        return boxes;

    const int boxTop   = kWaveY + 3;
    const int w        = m_tsBoxW > 0 ? m_tsBoxW : 34;
    const double view1 = m_viewStart + m_viewSpan;
    int lastRight = -1000000;

    for (const ap::BarMark& m : bars)
    {
        if (m.startSec < m_viewStart || m.startSec > view1)
            continue;
        const int x = secToX (m.startSec);

        TsStripBox b;
        // 画面最左端的方块（例如负偏移时的第 1 小节）若一半露在画面外，往里挪到完整可见
        int bx = x - w / 2;
        if (bx < kWaveX) bx = kWaveX;
        if (bx + w > kWaveX + kWaveW) bx = std::max (kWaveX, kWaveX + kWaveW - w);
        b.rc      = Rect { bx, boxTop, w, kTsBoxH };
        b.bar     = m.bar;
        b.beats   = m.beats;
        b.denom   = m.denom;
        b.changed = m.changed;
        b.bpm     = m.bpm;
        b.bpmChanged = m.bpmChanged;

        if (b.rc.x < lastRight + kTsBoxGap)
            continue;                       // 挤不下 → 跳过
        if (b.rc.x > kWaveX + kWaveW)
            break;
        lastRight = b.rc.x + b.rc.w;
        boxes.push_back (b);
    }
    return boxes;
}

void X11View::drawTimeSigStrip (const std::vector<TsStripBox>& boxes)
{
    // 条的底色 + 下沿分隔线（把「条」和「波形区」分开）
    fillRect (m_pixmap, Rect { kWaveX, kWaveY, kWaveW, kTsStripH }, px (CTsStripBg));
    fillRect (m_pixmap, Rect { kWaveX, kWaveY + kTsStripH - 1, kWaveW, 1 }, px (CTsStripSep));

    for (const TsStripBox& b : boxes)
    {
        fillRect (m_pixmap, b.rc, b.changed ? px (CTsSel) : px (CTsBoxBg));
        frameRect (m_pixmap, b.rc, b.changed ? px (CTsSel) : px (CTsStripSep));

        char label[32];
        std::snprintf (label, sizeof label, "%d/%d", b.beats, b.denom);
        drawTextCentered (m_xftDraw, b.rc, label,
                          b.changed ? xc (CText) : xc (CWhite), m_fontSmall);

        // BPM 变化点：方块右上角一个小圆点（独立于拍号变化的整块橙色）
        if (b.bpmChanged)
        {
            const Rect dot { b.rc.x + b.rc.w - 6, b.rc.y + 2, 4, 4 };
            fillRect (m_pixmap, dot, b.changed ? px (CText) : px (CTsSel));
        }
    }
}

bool X11View::waveTimeSigBoxAt (int x, int y, int& bar) const
{
    if (!m_backend || !m_backend->hasAudio ())
        return false;
    if (y >= kWaveY + kTsStripH)
        return false;                       // 落在波形区，不是拍号条

    const std::vector<TsStripBox> boxes = tsStripBoxes ();
    for (const TsStripBox& b : boxes)
    {
        // 命中域外扩 3px：方块不高，手抖一两个像素也该点得中
        const Rect hit { b.rc.x - 3, b.rc.y - 3, b.rc.w + 6, b.rc.h + 6 };
        if (hit.hit (x, y))
        {
            bar = b.bar;
            return true;
        }
    }
    return false;
}

// 该小节【实际生效】的拍号 = 「起小节 <= bar」的最后一条变化；没有就用全局默认。
void X11View::timeSigAtBar (int bar, int& beats, int& denom, bool& hasChange) const
{
    int b = m_backend ? m_backend->gridBeatsPerBar () : 4;
    int d = m_backend ? m_backend->gridBeatDenominator () : 4;
    if (b < 1) b = 4;
    if (d < 1) d = 4;
    bool has = false;
    std::vector<ap::TimeSigChange> changes;
    if (m_backend)
        m_backend->getTimeSigChanges (changes);
    for (const ap::TimeSigChange& c : changes)
    {
        if (c.bar == bar) has = true;
        if (c.bar <= bar) { b = c.beats; d = c.denom; }
    }
    beats = b;
    denom = d;
    hasChange = has;
}

// 不含本小节自身变化的「继承值」。用途：用户把某小节设成跟继承值一样时，
// 等于「这一小节没有变化」→ 应当取消变化点，而不是留一个橙块却毫无几何作用。
void X11View::inheritedTimeSigAtBar (int bar, int& beats, int& denom) const
{
    int b = m_backend ? m_backend->gridBeatsPerBar () : 4;
    int d = m_backend ? m_backend->gridBeatDenominator () : 4;
    if (b < 1) b = 4;
    if (d < 1) d = 4;
    std::vector<ap::TimeSigChange> changes;
    if (m_backend)
        m_backend->getTimeSigChanges (changes);
    for (const ap::TimeSigChange& c : changes)
        if (c.bar < bar) { b = c.beats; d = c.denom; }
    beats = b;
    denom = d;
}

void X11View::bpmAtBar (int bar, double& bpm, bool& hasChange) const
{
    float g = m_backend ? m_backend->gridBPM () : 0.0f;
    if (g <= 0.0f && m_tl.tempoValid) g = m_tl.bpm;
    if (g <= 0.0f) g = 120.0f;
    double b = static_cast<double> (g);
    bool has = false;
    std::vector<ap::TempoChange> changes;
    if (m_backend) m_backend->getBpmChanges (changes);
    for (const ap::TempoChange& c : changes)
    {
        if (c.bar == bar) has = true;
        if (c.bar <= bar) b = c.bpm;
    }
    bpm = b;
    hasChange = has;
}

double X11View::inheritedBpmAtBar (int bar) const
{
    float g = m_backend ? m_backend->gridBPM () : 0.0f;
    if (g <= 0.0f && m_tl.tempoValid) g = m_tl.bpm;
    if (g <= 0.0f) g = 120.0f;
    double b = static_cast<double> (g);
    std::vector<ap::TempoChange> changes;
    if (m_backend) m_backend->getBpmChanges (changes);
    for (const ap::TempoChange& c : changes)
        if (c.bar < bar) b = c.bpm;
    return b;
}

void X11View::syncTsPopupFields (int bar)
{
    int beats = 4, denom = 4;
    bool has = false;
    timeSigAtBar (bar, beats, denom, has);
    double bpm = 120.0;
    bool bpmHas = false;
    bpmAtBar (bar, bpm, bpmHas);
    m_tsPopupBar          = bar;
    m_tsPopupBeats        = beats;
    m_tsPopupDenom        = denom;
    m_tsPopupHasChange    = has;
    m_tsPopupBpm          = bpm;
    m_tsPopupBpmHasChange = bpmHas;
}

void X11View::openTimeSigPopup (int bar)
{
    if (!m_backend || !m_backend->hasAudio ())
        return;

    m_helpVisible = false;      // 别和帮助层叠在一起
    m_tsPopupVisible = true;
    syncTsPopupFields (bar);

    m_hotId = ID_NONE;          // 别让底下的按钮留着「热」态
    m_dirty = true;
}

void X11View::closeTimeSigPopup ()
{
    if (!m_tsPopupVisible)
        return;
    m_tsPopupVisible = false;
    m_tsPopupBtns.clear ();
    m_dirty = true;
}

void X11View::applyTimeSigChange (int bar, int beats, int denom)
{
    if (!m_backend)
        return;

    int inhB = 4, inhD = 4;
    inheritedTimeSigAtBar (bar, inhB, inhD);

    const bool same = (beats == inhB && denom == inhD);
    if (same)
        m_backend->clearTimeSigChange (bar);     // 选的就是继承值 → 等于取消
    else
        m_backend->setTimeSigChange (bar, beats, denom);

    // 面板留在屏幕上，方便连着调分子 / 分母 / 速度
    syncTsPopupFields (bar);
    m_dirty = true;
}

void X11View::removeTimeSigChange (int bar)
{
    if (!m_backend)
        return;
    m_backend->clearTimeSigChange (bar);
    syncTsPopupFields (bar);
    m_dirty = true;
}

void X11View::applyBpmChange (int bar, double bpm)
{
    if (!m_backend)
        return;
    if (bpm < 20.0)  bpm = 20.0;
    if (bpm > 400.0) bpm = 400.0;
    bpm = std::floor (bpm + 0.5);

    const double inh = std::floor (inheritedBpmAtBar (bar) + 0.5);
    if (std::fabs (bpm - inh) < 0.5)
        m_backend->clearBpmChange (bar);     // 改回继承值 → 等于取消
    else
        m_backend->setBpmChange (bar, bpm);

    syncTsPopupFields (bar);
    m_dirty = true;
}

void X11View::removeBpmChange (int bar)
{
    if (!m_backend)
        return;
    m_backend->clearBpmChange (bar);
    syncTsPopupFields (bar);
    m_dirty = true;
}

// 弹层按钮布局：绘制与命中测试共用同一份（同 tsStripBoxes 的理由）。
// 面板很窄时按可用宽度收缩按钮 / 间距，保证弹层始终完整可见。
void X11View::layoutTsPopup ()
{
    m_tsPopupBtns.clear ();

    const int padX = 14, labelW = 34, headH = 30, rowH = 30, removeH = 22, hintH = 18;
    const int maxRowW = std::max (120, m_w - 8 - padX * 2 - labelW - 6);

    int btnW = 34;
    int gap  = 5;
    int row1Need = kTsBeatChoiceCount * (btnW + gap) - gap;
    if (row1Need > maxRowW)
    {
        gap = 3;
        row1Need = kTsBeatChoiceCount * (btnW + gap) - gap;
        if (row1Need > maxRowW)
            btnW = std::max (16, (maxRowW - gap * (kTsBeatChoiceCount - 1)) / kTsBeatChoiceCount);
    }
    const int btnH = 22;
    const int bpmBoxW = 52;

    const int row1W = labelW + 6 + kTsBeatChoiceCount  * (btnW + gap) - gap;
    const int row2W = labelW + 6 + kTsDenomChoiceCount * (btnW + gap) - gap;
    const int row3W = labelW + 6 + btnW + gap + bpmBoxW + gap + btnW;
    const int cancelCount = (m_tsPopupHasChange ? 1 : 0) + (m_tsPopupBpmHasChange ? 1 : 0);
    const int cancelH = cancelCount > 0 ? 26 : 0;
    const int boxW  = std::max (std::max (row1W, row2W), row3W) + padX * 2;
    const int boxH  = headH + rowH * 3 + hintH + cancelH + 10;

    const int boxX = std::max (0, (m_w - boxW) / 2);
    const int boxY = std::max (0, (m_h - boxH) / 2);
    m_tsPopupBox = Rect { boxX, boxY, boxW, boxH };

    const int startX = m_tsPopupBox.x + padX + labelW + 6;
    int y = m_tsPopupBox.y + headH;
    int x = startX;
    for (int i = 0; i < kTsBeatChoiceCount; ++i)
    {
        TsPopupBtn b;
        b.rc    = Rect { x, y, btnW, btnH };
        b.kind  = 0;
        b.value = kTsBeatChoices[i];
        m_tsPopupBtns.push_back (b);
        x += btnW + gap;
    }
    y += rowH;
    x = startX;
    for (int i = 0; i < kTsDenomChoiceCount; ++i)
    {
        TsPopupBtn b;
        b.rc    = Rect { x, y, btnW, btnH };
        b.kind  = 1;
        b.value = kTsDenomChoices[i];
        m_tsPopupBtns.push_back (b);
        x += btnW + gap;
    }

    // 第三排：速度 [−] [数值框] [＋]
    y += rowH;
    x = startX;
    {
        TsPopupBtn b;
        b.rc = Rect { x, y, btnW, btnH };
        b.kind = 2;
        b.value = 0;
        m_tsPopupBtns.push_back (b);
        x += btnW + gap;

        m_tsPopupBpmBox = Rect { x, y, bpmBoxW, btnH };
        x += bpmBoxW + gap;

        TsPopupBtn p;
        p.rc = Rect { x, y, btnW, btnH };
        p.kind = 3;
        p.value = 0;
        m_tsPopupBtns.push_back (p);
    }

    y += rowH;
    y += hintH;
    if (cancelCount > 0)
    {
        const int totalW = boxW - padX * 2;
        if (cancelCount == 1)
        {
            TsPopupBtn b;
            b.rc    = Rect { m_tsPopupBox.x + padX, y, totalW, removeH };
            b.kind  = m_tsPopupHasChange ? 4 : 5;
            b.value = 0;
            m_tsPopupBtns.push_back (b);
        }
        else
        {
            const int w = (totalW - gap) / 2;
            TsPopupBtn b1;
            b1.rc    = Rect { m_tsPopupBox.x + padX, y, w, removeH };
            b1.kind  = 4;
            b1.value = 0;
            m_tsPopupBtns.push_back (b1);
            TsPopupBtn b2;
            b2.rc    = Rect { m_tsPopupBox.x + padX + w + gap, y, w, removeH };
            b2.kind  = 5;
            b2.value = 0;
            m_tsPopupBtns.push_back (b2);
        }
    }
}

void X11View::paintTimeSigPopup (XftDraw* xd)
{
    if (!m_backend || !m_backend->hasAudio ())
        return;

    layoutTsPopup ();

    // 面板底 + 边框。
    // ⚠️ X11 的 FillRect 没有 alpha 通道，铺不出 macOS / Windows 端那种半透明遮罩
    //    （那要引 XRender 的 Picture）。这里改用不透明浅色面板：本层本来就是模态的
    //    —— 弹层可见时任何点击都先交给它（见 onTimeSigPopupClick），不会误触底下控件。
    fillRect (m_pixmap, m_tsPopupBox, px (CBtnFace));
    frameRect (m_pixmap, m_tsPopupBox, px (CBtnEdge));

    char title[64];
    std::snprintf (title, sizeof title, "第 %d 小节  拍号 / 速度", m_tsPopupBar);
    drawText (xd, m_tsPopupBox.x + 14, m_tsPopupBox.y + 8 + m_font->ascent,
              title, xc (CCheckOn), m_fontBold);

    // 三排的行标签（与 layoutTsPopup 的 headH / rowH 对应）
    drawText (xd, m_tsPopupBox.x + 14,
              m_tsPopupBox.y + 30 + 4 + m_fontSmall->ascent,
              "分子", xc (CTextDim), m_fontSmall);
    drawText (xd, m_tsPopupBox.x + 14,
              m_tsPopupBox.y + 60 + 4 + m_fontSmall->ascent,
              "分母", xc (CTextDim), m_fontSmall);
    drawText (xd, m_tsPopupBox.x + 14,
              m_tsPopupBox.y + 90 + 4 + m_fontSmall->ascent,
              "速度", xc (CTextDim), m_fontSmall);

    // 速度数值框（该小节生效的 BPM）
    {
        fillRect (m_pixmap, m_tsPopupBpmBox,
                  m_tsPopupBpmHasChange ? px (CTsSel) : px (CWhite));
        frameRect (m_pixmap, m_tsPopupBpmBox,
                   m_tsPopupBpmHasChange ? px (CTsSel) : px (CBtnEdge));
        char val[32];
        std::snprintf (val, sizeof val, "%d",
                       static_cast<int> (m_tsPopupBpm + 0.5));
        drawTextCentered (xd, m_tsPopupBpmBox, val, xc (CText), m_fontSmall);
    }

    // 底部提示
    drawText (xd, m_tsPopupBox.x + 14,
              m_tsPopupBox.y + 120 + 4 + m_fontSmall->ascent,
              "速度从本小节起生效；点 - / + 调整，Shift 一次 5",
              xc (CTextDim), m_fontSmall);

    for (const TsPopupBtn& b : m_tsPopupBtns)
    {
        const bool sel = (b.kind == 0 && b.value == m_tsPopupBeats)
                      || (b.kind == 1 && b.value == m_tsPopupDenom);
        const bool isCancel = (b.kind == 4 || b.kind == 5);

        unsigned long bg = px (CWhite);
        XftColor*     fg = xc (CText);
        if (isCancel)          { bg = px (CTsRemove); fg = xc (CWhite); }
        else if (sel)          { bg = px (CTsSel);    fg = xc (CText); }

        fillRect (m_pixmap, b.rc, bg);
        frameRect (m_pixmap, b.rc, isCancel ? px (CTsRemove) : px (CBtnEdge));

        if (b.kind == 4)
        {
            drawTextCentered (xd, b.rc, "取消拍号变化", fg, m_fontSmall);
        }
        else if (b.kind == 5)
        {
            drawTextCentered (xd, b.rc, "取消速度变化", fg, m_fontSmall);
        }
        else if (b.kind == 2 || b.kind == 3)
        {
            drawTextCentered (xd, b.rc, (b.kind == 3) ? "+" : "-", fg, m_fontSmall);
        }
        else
        {
            char label[32];
            std::snprintf (label, sizeof label, "%d", b.value);
            drawTextCentered (xd, b.rc, label, fg, m_fontSmall);
        }
    }
}

// 弹层可见时，点击先交给它。返回 true = 事件已被吃掉（调用方直接 return）。
bool X11View::onTimeSigPopupClick (int x, int y, unsigned state)
{
    if (!m_tsPopupVisible)
        return false;

    for (const TsPopupBtn& b : m_tsPopupBtns)
    {
        const Rect hit { b.rc.x - 2, b.rc.y - 2, b.rc.w + 4, b.rc.h + 4 };
        if (!hit.hit (x, y))
            continue;
        if (b.kind == 0)
            applyTimeSigChange (m_tsPopupBar, b.value, m_tsPopupDenom);
        else if (b.kind == 1)
            applyTimeSigChange (m_tsPopupBar, m_tsPopupBeats, b.value);
        else if (b.kind == 2 || b.kind == 3)
        {
            const double step = (state & ShiftMask) ? 5.0 : 1.0;
            applyBpmChange (m_tsPopupBar, m_tsPopupBpm + (b.kind == 3 ? step : -step));
        }
        else if (b.kind == 4)
            removeTimeSigChange (m_tsPopupBar);
        else
            removeBpmChange (m_tsPopupBar);
        return true;
    }

    closeTimeSigPopup ();       // 点面板外 = 关闭
    return true;
}

//------------------------------------------------------------------------------
// 交互
//------------------------------------------------------------------------------
//------------------------------------------------------------------------------
// 打开作者 B 站主页（点底部页脚宣传语时调用）
//
// Linux 没有「用默认程序打开 URL」的系统 API，事实标准是拉 xdg-open。
//
// ⚠️ 三个必须点，缺一个都会出问题：
//  1) 不能用 system()：它同步等命令退出，GUI 线程会被拖住，直接影响音频调度
//     （宿主是实时音频程序）。所以 fork 之后父进程立刻返回。
//  2) 子进程里 exec 失败必须 _exit(127)，绝不能 return —— return 会一路退回
//     宿主的调用栈上继续执行，等于把宿主进程又跑一遍，行为完全不可预期。
//  3) 用「双 fork」而不是给 SIGCHLD 设 SIG_IGN：后者改的是**整个宿主进程**的
//     全局信号处置，会破坏宿主自己的子进程管理（它可能有音频/更新子进程）。
//     双 fork 让真正干活的孙子进程被 init 收养；父进程只回收中间那层，
//     而中间层 fork 完就 _exit，所以 waitpid 是微秒级、不会卡住界面。
//
// ⚠️ 已知差异：本端没有做「鼠标移上去变手型」。X11 要按区域换光标必须自己
//    XCreateFontCursor + 在 motion 事件里 XDefineCursor/XUndefineCursor 来回切，
//    而 Linux 端从未在真机验证过 —— 宁可不写，也不加一段没人验证过的光标逻辑。
//    点击本身可用；macOS / Windows 两端是有手型光标的。
//------------------------------------------------------------------------------
static void openBrandHome ()
{
    const pid_t mid = ::fork ();
    if (mid < 0)
    {
        ap::crashLog ("作者主页打开失败：fork 失败（%s）", ap::kBrandHomeUrl);
        return;
    }

    if (mid == 0)
    {
        // ---- 中间层子进程：只负责再 fork 一次，然后立刻退出 ----
        const pid_t child = ::fork ();
        if (child == 0)
        {
            // ---- 真正干活的孙子进程 ----
            ::setsid ();   // 脱离会话：宿主退出时不会顺手把浏览器带走
            ::execlp ("xdg-open", "xdg-open", ap::kBrandHomeUrl, nullptr);
            // 精简桌面环境里可能没有 xdg-open，退而用 GNOME 的 gio
            ::execlp ("gio", "gio", "open", ap::kBrandHomeUrl, nullptr);
            ::_exit (127);   // 两个都没有：直接死掉，别再往下走
        }
        ::_exit (0);
    }

    int status = 0;
    ::waitpid (mid, &status, 0);   // 只等中间层（它 fork 完就退了），不会阻塞
}

//------------------------------------------------------------------------------
// 检测更新（curl / wget 后台线程；结果用原子信号送回 GUI 线程）
//------------------------------------------------------------------------------
namespace {

bool linuxHttpText (const std::string& url, std::string& out)
{
    const std::string cmd = "curl -fsSL --max-time 8 '" + url + "' 2>/dev/null || "
                            "wget -qO- --timeout=8 '" + url + "' 2>/dev/null";
    FILE* f = ::popen (cmd.c_str (), "r");
    if (!f) return false;
    char buf[4096];
    size_t n;
    while ((n = std::fread (buf, 1, sizeof buf, f)) > 0) out.append (buf, n);
    const int rc = ::pclose (f);
    return rc == 0 && !out.empty ();
}

bool linuxHttpFile (const std::string& url, const std::string& dest)
{
    const std::string cmd = "curl -fsSL --max-time 600 -o '" + dest + "' '" + url + "' 2>/dev/null || "
                            "wget -q -O '" + dest + "' --timeout=30 '" + url + "' 2>/dev/null";
    if (std::system (cmd.c_str ()) != 0) return false;
    return ::access (dest.c_str (), R_OK) == 0;
}

std::string linuxPluginBundle ()
{
    FILE* f = std::fopen ("/proc/self/maps", "r");
    if (f)
    {
        char line[2048];
        while (std::fgets (line, sizeof line, f))
        {
            const char* pos = std::strstr (line, ".vst3");
            if (!pos) continue;
            const char* slash = std::strchr (line, '/');
            if (!slash) continue;
            std::string p (slash, pos - slash + 5);
            std::fclose (f);
            return p;
        }
        std::fclose (f);
    }
    const char* home = std::getenv ("HOME");
    return home ? (std::string (home) + "/.vst3/DaweiDrumScore.vst3") : std::string ();
}

std::string findExtractedVst3 (const std::string& dir)
{
    const std::string cmd = "find '" + dir + "' -maxdepth 2 -name '*.vst3' -type d 2>/dev/null | head -1";
    FILE* f = ::popen (cmd.c_str (), "r");
    if (!f) return std::string ();
    char buf[1024] = {0};
    if (!std::fgets (buf, sizeof buf, f)) { ::pclose (f); return std::string (); }
    ::pclose (f);
    std::string s (buf);
    while (!s.empty () && (s.back () == '\n' || s.back () == '\r')) s.pop_back ();
    return s;
}

std::string sha256FileHex (const std::string& path)
{
    FILE* f = std::fopen (path.c_str (), "rb");
    if (!f) return std::string ();
    ap::update::Sha256 h;
    char buf[65536];
    size_t n;
    while ((n = std::fread (buf, 1, sizeof buf, f)) > 0) h.update (buf, n);
    std::fclose (f);
    return h.finalHex ();
}

} // namespace

void X11View::toggleUpdatePopup ()
{
    if (m_upPopupVisible) { closeUpdatePopup (); return; }
    m_helpVisible = false;
    if (m_tsPopupVisible) closeTimeSigPopup ();
    m_upPopupVisible = true;
    m_dirty = true;
    startUpdateCheck (false);
}

void X11View::closeUpdatePopup ()
{
    if (!m_upPopupVisible) return;
    m_upPopupVisible = false;
    m_upPopupBtns.clear ();
    m_dirty = true;
}

void X11View::startUpdateCheck (bool silent)
{
    if (m_upBusy) return;
    m_upBusy = true;
    m_upState = kUpChecking;
    if (!silent) m_upDetail.clear ();
    m_dirty = true;

    std::thread ([this] ()
    {
        std::string body;
        if (!linuxHttpText (ap::update::kLatestApiUrl, body))
            body.clear ();
        if (body.empty ())
        {
            // API 被墙 / 限流：读 releases/latest 的最终跳转地址拿 tag
            FILE* f = ::popen ("curl -fsSLI -o /dev/null -w '%{url_effective}' --max-time 8 "
                               "'https://github.com/780566922/dawei-drumscore/releases/latest' 2>/dev/null", "r");
            char buf[1024] = {0};
            if (f && std::fgets (buf, sizeof buf, f)) { /* ok */ }
            if (f) ::pclose (f);
            std::string eff (buf);
            const size_t pos = eff.find ("/tag/");
            if (pos != std::string::npos)
            {
                std::string tag = eff.substr (pos + 5);
                while (!tag.empty () && (tag.back () == '\n' || tag.back () == '\r')) tag.pop_back ();
                if (!tag.empty ()) body = "TAG:" + tag;
            }
        }
        {
            std::lock_guard<std::mutex> lk (m_upMutex);
            m_upSignalBody = body;
        }
        m_upSignal.store (1);
    }).detach ();
}

void X11View::startUpdateDownload ()
{
    if (m_upBusy) return;
    if (m_upState != kUpAvailable && m_upState != kUpDownloadFailed) return;
    m_upBusy = true;
    m_upState = kUpDownloading;
    m_dirty = true;

    std::thread ([this] ()
    {
        const std::string dir = "/tmp/DaweiDrumScore-update-" + std::to_string ((long) ::getpid ());
        ::mkdir (dir.c_str (), 0700);
        const std::string tgz = dir + "/update.tar.gz";
        bool ok = false;
        for (const std::string& url : ap::update::downloadCandidates (m_upAssetUrl))
        {
            if (linuxHttpFile (url, tgz)) { ok = true; break; }
        }
        std::string result;
        if (!ok)
            result = "fail:下载失败（已尝试全部下载线路）";
        else
        {
            if (!m_upSha.empty ())
            {
                std::string got = sha256FileHex (tgz);
                std::string want = m_upSha;
                for (char& c : got)  c = (char) std::tolower ((unsigned char) c);
                for (char& c : want) c = (char) std::tolower ((unsigned char) c);
                if (got != want) result = "fail:安装包校验失败（文件不完整），请重试";
            }
            if (result.empty ())
            {
                const std::string outDir = dir + "/x";
                ::mkdir (outDir.c_str (), 0700);
                const std::string tarCmd = "tar -xzf '" + tgz + "' -C '" + outDir + "' 2>/dev/null";
                if (std::system (tarCmd.c_str ()) != 0)
                    result = "fail:无法解压更新包";
                else
                {
                    const std::string neu = findExtractedVst3 (outDir);
                    const std::string bundle = linuxPluginBundle ();
                    if (neu.empty () || bundle.empty ())
                        result = "fail:找不到当前插件目录，请打开发布页手动安装";
                    else
                    {
                        const std::string bak = dir + "/backup.bak";
                        const std::string cp  = "cp -R '" + bundle + "' '" + bak + "' && rm -rf '" + bundle
                                              + "' && cp -R '" + neu + "' '" + bundle + "'";
                        if (std::system (cp.c_str ()) != 0)
                        {
                            // 失败：恢复备份
                            std::system (("rm -rf '" + bundle + "' && cp -R '" + bak + "' '" + bundle + "'").c_str ());
                            result = "fail:没有写入权限，请打开发布页手动安装";
                        }
                        else
                        {
                            if (::access (bundle.c_str (), F_OK) == 0 && ::access ((bundle + "/Contents").c_str (), X_OK) == 0)
                            {
                                std::system (("rm -rf '" + dir + "'").c_str ());
                                result = "ok";
                            }
                            else
                            {
                                std::system (("rm -rf '" + bundle + "' && cp -R '" + bak + "' '" + bundle + "'").c_str ());
                                result = "fail:安装校验失败，已恢复原版本";
                            }
                        }
                    }
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk (m_upMutex);
            m_upSignalBody = result;
        }
        m_upSignal.store (2);
    }).detach ();
}

void X11View::pumpUpdateSignal ()
{
    const int sig = m_upSignal.exchange (0);
    if (sig == 0) return;
    std::string body;
    {
        std::lock_guard<std::mutex> lk (m_upMutex);
        body.swap (m_upSignalBody);
    }
    m_upBusy = false;
    if (sig == 1)
    {
        ap::update::Release rel;
        bool ok = false;
        if (body.compare (0, 4, "TAG:") == 0)
        {
            rel = ap::update::releaseFromTag (body.substr (4), ap::update::kLinux);
            ok = true;
        }
        else
            ok = ap::update::parseLatestRelease (body, rel);

        if (ok)
        {
            if (ap::update::isNewerVersion (rel.version, ap::kPluginVersion))
            {
                m_upState = kUpAvailable;
                m_upHasNew = true;
                m_upVersion = rel.version;
                ap::update::Asset a;
                if (ap::update::pickUpdateAsset (rel.assets, rel.tag, ap::update::kLinux, a))
                {
                    m_upAssetUrl = a.url; m_upSha = a.sha256; m_upSize = a.size;
                }
                else
                {
                    bool o = false;
                    const std::string nm = ap::update::expectedAssetName (rel.tag, ap::update::kLinux, o);
                    m_upAssetUrl = "https://github.com/" + std::string (ap::update::kRepoSlug)
                                 + "/releases/download/" + rel.tag + "/" + nm;
                    m_upSha.clear ();
                }
            }
            else
            {
                m_upState = kUpLatest;
                m_upHasNew = false;
            }
        }
        else
        {
            m_upState = kUpIdle;
            m_upDetail = "检查更新失败（网络不可用或版本库不可达）";
        }
    }
    else if (sig == 2)
    {
        if (body == "ok")
        {
            m_upState = kUpInstalled;
            m_upDetail.clear ();
        }
        else
        {
            m_upState = kUpInstallFailed;
            if (body.compare (0, 5, "fail:") == 0) m_upDetail = body.substr (5);
            else m_upDetail = body.empty () ? "更新失败" : body;
        }
    }
    m_dirty = true;
}

void X11View::layoutUpdatePopup ()
{
    m_upPopupBtns.clear ();
    std::string title;
    std::vector<std::string> lines;
    std::vector<int> actions;
    char b[256];
    switch (m_upState)
    {
        case kUpChecking: title = "检查更新"; lines = { "正在连接 GitHub 查看最新版本…" }; actions = { 3 }; break;
        case kUpLatest: title = "已是最新版本";
                        lines = { std::string ("当前版本 v") + ap::kPluginVersion, "已是最新版本" }; actions = { 1, 3 }; break;
        case kUpAvailable: title = "发现新版本 v" + m_upVersion;
                           lines = { std::string ("当前版本 v") + ap::kPluginVersion,
                                     "新版本 v" + m_upVersion,
                                     "下载完成后自动更新；失败会自动恢复原版本" };
                           actions = { 2, 3 }; break;
        case kUpDownloading: title = "正在下载 v" + m_upVersion; lines = { "正在下载更新包…" }; actions = { }; break;
        case kUpDownloadFailed: title = "下载失败";
                                lines = { m_upDetail.empty () ? std::string ("下载失败") : m_upDetail,
                                          "可以重试，或打开发布页手动下载" }; actions = { 2, 3 }; break;
        case kUpInstalling: title = "正在安装更新"; lines = { "正在安装，请稍候…" }; actions = { }; break;
        case kUpInstallFailed: title = "更新失败";
                               lines = { m_upDetail.empty () ? std::string ("更新失败") : m_upDetail,
                                         "当前版本仍可正常使用；也可打开发布页手动下载" };
                               actions = { 3 }; break;
        case kUpInstalled: title = "更新完成";
                           lines = { "已更新到 v" + m_upVersion, "重启 MuseScore 后生效" };
                           actions = { 0, 3 }; break;
        default: title = "检查更新";
                 if (!m_upDetail.empty ()) lines.push_back (m_upDetail);
                 lines.push_back (std::string ("当前版本 v") + ap::kPluginVersion);
                 lines.push_back ("点「检测更新」查看是否有新版本");
                 actions = { 1, 3 }; break;
    }

    const int padX = 16, lineH = 20, titleH = 32, btnH = 26, btnW = 96, gap = 8;
    int contentW = 320;
    for (const std::string& l : lines)
        contentW = std::max (contentW, (int) (l.size () * 12.5) + 8);
    const int nBtn = (int) actions.size ();
    if (nBtn > 0) contentW = std::max (contentW, nBtn * btnW + (nBtn - 1) * gap);
    const int boxW = contentW + padX * 2;
    const int boxH = titleH + (int) lines.size () * lineH + (nBtn > 0 ? 28 + btnH : 0) + 16;
    const int boxX = std::max (0, (m_w - boxW) / 2);
    const int boxY = std::max (0, (m_h - boxH) / 2);
    m_upPopupBox = Rect { boxX, boxY, boxW, boxH };

    if (nBtn > 0)
    {
        const int totalW = nBtn * btnW + (nBtn - 1) * gap;
        int x = m_upPopupBox.x + (boxW - totalW) / 2;
        const int y = m_upPopupBox.y + boxH - 16 - btnH;
        for (int a : actions)
        {
            UpPopupBtn btn;
            btn.rc = Rect { x, y, btnW, btnH };
            btn.action = a;
            m_upPopupBtns.push_back (btn);
            x += btnW + gap;
        }
    }
}

void X11View::paintUpdatePopup (XftDraw* xd)
{
    layoutUpdatePopup ();
    // 不透明浅色卡片（同拍号弹层：X11 FillRect 无 alpha）
    fillRect (m_pixmap, Rect { 0, 0, m_w, m_h }, px (CBtnFace));
    fillRect (m_pixmap, m_upPopupBox, px (CWhite));
    frameRect (m_pixmap, m_upPopupBox, px (CBtnEdge));

    std::string title;
    std::vector<std::string> lines;
    switch (m_upState)
    {
        case kUpChecking: title = "检查更新"; lines = { "正在连接 GitHub 查看最新版本…" }; break;
        case kUpLatest: title = "已是最新版本"; lines = { std::string ("当前版本 v") + ap::kPluginVersion, "已是最新版本" }; break;
        case kUpAvailable: title = "发现新版本 v" + m_upVersion;
                           lines = { std::string ("当前版本 v") + ap::kPluginVersion, "新版本 v" + m_upVersion,
                                     "下载完成后自动更新；失败会自动恢复原版本" }; break;
        case kUpDownloading: title = "正在下载 v" + m_upVersion; lines = { "正在下载更新包…" }; break;
        case kUpDownloadFailed: title = "下载失败";
                                lines = { m_upDetail.empty () ? std::string ("下载失败") : m_upDetail,
                                          "可以重试，或打开发布页手动下载" }; break;
        case kUpInstalling: title = "正在安装更新"; lines = { "正在安装，请稍候…" }; break;
        case kUpInstallFailed: title = "更新失败";
                               lines = { m_upDetail.empty () ? std::string ("更新失败") : m_upDetail,
                                         "当前版本仍可正常使用；也可打开发布页手动下载" }; break;
        case kUpInstalled: title = "更新完成"; lines = { "已更新到 v" + m_upVersion, "重启 MuseScore 后生效" }; break;
        default: title = "检查更新";
                 if (!m_upDetail.empty ()) lines.push_back (m_upDetail);
                 lines.push_back (std::string ("当前版本 v") + ap::kPluginVersion);
                 lines.push_back ("点「检测更新」查看是否有新版本"); break;
    }

    drawText (xd, m_upPopupBox.x + 16, m_upPopupBox.y + 8 + m_font->ascent,
              title.c_str (), xc (CText), m_fontBold);
    int y = m_upPopupBox.y + 32;
    for (const std::string& l : lines)
    {
        drawText (xd, m_upPopupBox.x + 16, y + m_fontSmall->ascent,
                  l.c_str (), xc (CTextDim), m_fontSmall);
        y += 20;
    }

    for (const UpPopupBtn& b : m_upPopupBtns)
    {
        fillRect (m_pixmap, b.rc, px (CWhite));
        frameRect (m_pixmap, b.rc, px (CBtnEdge));
        const char* label = (b.action == 1) ? "检测更新"
                          : (b.action == 2) ? "下载更新"
                          : (b.action == 3) ? "打开发布页" : "关闭";
        drawTextCentered (xd, b.rc, label, xc (CText), m_fontSmall);
    }
}

bool X11View::onUpdatePopupClick (int x, int y, unsigned state)
{
    (void) state;
    if (!m_upPopupVisible) return false;
    layoutUpdatePopup ();
    for (const UpPopupBtn& b : m_upPopupBtns)
    {
        const Rect hit { b.rc.x - 2, b.rc.y - 2, b.rc.w + 4, b.rc.h + 4 };
        if (!hit.hit (x, y)) continue;
        if (b.action == 1) startUpdateCheck (false);
        else if (b.action == 2) startUpdateDownload ();
        else if (b.action == 3)
        {
            const pid_t mid = ::fork ();
            if (mid == 0)
            {
                const pid_t child = ::fork ();
                if (child == 0)
                {
                    ::setsid ();
                    ::execlp ("xdg-open", "xdg-open", ap::update::kReleasesPageUrl, nullptr);
                    ::execlp ("gio", "gio", "open", ap::update::kReleasesPageUrl, nullptr);
                    ::_exit (127);
                }
                ::_exit (0);
            }
            if (mid > 0) { int st = 0; ::waitpid (mid, &st, 0); }
        }
        else closeUpdatePopup ();
        return true;
    }
    if (m_upState != kUpDownloading && m_upState != kUpInstalling)
        closeUpdatePopup ();
    return true;
}

void X11View::onButtonPress (int x, int y, unsigned state)
{
    // 更新浮层最先：它可见时任何点击都交给它（下载中不许点外面关掉）
    if (onUpdatePopupClick (x, y, state))
        return;

    // 拍号设置弹层是模态的：它可见时任何点击都先交给它
    //（点按钮 = 应用；点面板外 = 关闭）。不是弹层时它返回 false，落到下面。
    if (onTimeSigPopupClick (x, y, state))
        return;

    // 使用指南铺满整块面板，任何点击都只表示「知道了」。
    if (m_helpVisible)
    {
        m_helpVisible = false;
        m_pressedId = ID_NONE;
        m_dirty = true;
        return;
    }

    if (m_browserOpen)
    {
        browserClick (x, y);
        m_dirty = true;
        return;
    }

    m_pressedId = ID_NONE;

    // 页脚宣传语：点一下用系统默认浏览器打开作者 B 站主页。
    // ⚠️ 必须放在「波形区」之前判：rBrand 紧贴在波形区下方，命中域不能重叠。
    if (rBrand.hit (x, y))
    {
        openBrandHome ();
        return;
    }

    // 顶部拍号条：点中方块 = 弹出该小节的拍号设置。
    // ⚠️ 两种情况都要把点击「吃掉」：命中方块要开面板；没命中也不能掉进下面的
    //    「平移」分支 —— 否则点一下条会把视野挪走，纯属意外。
    if (m_backend && m_backend->hasAudio ()
        && Rect { kWaveX, kWaveY, kWaveW, kTsStripH }.hit (x, y))
    {
        int bar = 0;
        if (waveTimeSigBoxAt (x, y, bar))
            openTimeSigPopup (bar);
        m_dirty = true;
        return;
    }

    // 波形区
    if (Rect { kWaveX, kWaveY, kWaveW, kWaveH }.hit (x, y) && m_backend && m_backend->hasAudio ())
    {
        m_dragging = true;
        m_dragStartX = x;
        m_dragOffset = ((state & ControlMask) != 0) || ((state & Mod1Mask) != 0);
        // 改偏移时记 offset，平移视野时记 viewStart —— 两者互斥，复用同一个字段。
        m_dragStartVal = m_dragOffset ? m_backend->offsetSec () : m_viewStart;

        // 平移视野 = 用户在主动看别处 → 暂停自动跟随 2 秒（拖完自然恢复）。
        // 改偏移【不算】：那只动网格锚点，播放头本身没被挪走。
        if (!m_dragOffset)
            markUserScrolling ();

        // 不再有「点击 / 拖动 = 定位播放头」：音频位置完全由宿主驱动，
        // 手动把它拽走只会和谱面播放头分家，还得再点一次「回到播放头」才能恢复。
        m_dirty = true;
        return;
    }

    // 音量滑块
    if (rVolume.hit (x, y) && m_backend)
    {
        m_dragVolume = true;
        const float v = static_cast<float> (x - rVolume.x) /
                        static_cast<float> (rVolume.w - 1);
        m_backend->setVolume (std::max (0.0f, std::min (1.0f, v)));
        m_dirty = true;
        return;
    }

    // 按钮
    int id = ID_NONE;
    if (rOpenBtn.hit (x, y))     id = ID_OPEN;
    else if (rHelpBtn.hit (x, y)) id = ID_HELP;
    else if (rUpdateBtn.hit (x, y)) id = ID_UPDATE;
    else if (rZoomOut.hit (x, y)) id = ID_ZOOM_OUT;
    else if (rZoomIn.hit (x, y))  id = ID_ZOOM_IN;
    else if (rZoomFit.hit (x, y)) id = ID_ZOOM_FIT;
    else if (rBack.hit (x, y))    id = ID_BACK;
    else if (rOffsetZero.hit (x, y)) id = ID_OFFSET_ZERO;
    else if (rGridChk.hit (x, y)) id = ID_GRID;
    else if (rNumChk.hit (x, y))  id = ID_NUM;
    else if (rBpmUp.hit (x, y))   id = ID_BPM_UP;
    else if (rBpmDown.hit (x, y)) id = ID_BPM_DOWN;
    else if (rBpmBox.hit (x, y))  id = ID_BPM_BOX;
    else if (rTimeSig.hit (x, y)) id = ID_TIMESIG;

    if (id != ID_NONE)
    {
        m_pressedId = id;
        actionFor (id);
        m_dirty = true;
    }
}

void X11View::onButtonRelease (int x, int y, unsigned /*state*/)
{
    (void) x; (void) y;
    if (m_dragging)
        m_lastUserScrollAt = nowSec ();   // 松手后再等 2 秒才恢复跟随
    m_dragging = false;
    m_dragVolume = false;
    m_pressedId = ID_NONE;
    m_dirty = true;
}

void X11View::onMotion (int x, int y, unsigned state)
{
    if (m_dragging && m_backend)
    {
        if (m_dragOffset)
        {
            const double dxSec = (x - m_dragStartX) / static_cast<double> (kWaveW) * m_viewSpan;
            double v = m_dragStartVal + dxSec;
            if (state & ShiftMask)
                v = m_dragStartVal + dxSec * 0.1;
            if (v >  3600.0) v =  3600.0;
            if (v < -3600.0) v = -3600.0;
            m_backend->setOffsetSec (static_cast<float> (v));
        }
        else if (kWaveW > 0 && m_viewSpan > 0.0)
        {
            // 平移视野（抓手）：把内容往右拉 → 视野往左移，看到更早的音频。
            const double dxSec = (x - m_dragStartX) / static_cast<double> (kWaveW) * m_viewSpan;
            m_viewStart = m_dragStartVal - dxSec;
            clampView ();
            markUserScrolling ();
        }
        m_dirty = true;
        return;
    }

    if (m_dragVolume && m_backend)
    {
        const float v = static_cast<float> (x - rVolume.x) /
                        static_cast<float> (rVolume.w - 1);
        m_backend->setVolume (std::max (0.0f, std::min (1.0f, v)));
        m_dirty = true;
        return;
    }

    // hover 高亮
    // 使用指南 / 拍号弹层挡在上面时不做任何悬停高亮 —— 否则鼠标划过会看到底下的
    // 按钮隔着说明文字亮起来，像是说明本身就是个按钮。
    if (m_helpVisible || m_tsPopupVisible || m_upPopupVisible)
    {
        if (m_hotId != ID_NONE)
        {
            m_hotId = ID_NONE;
            m_dirty = true;
        }
        return;
    }

    int id = ID_NONE;
    if (rOpenBtn.hit (x, y))     id = ID_OPEN;
    else if (rHelpBtn.hit (x, y)) id = ID_HELP;
    else if (rUpdateBtn.hit (x, y)) id = ID_UPDATE;
    else if (rZoomOut.hit (x, y)) id = ID_ZOOM_OUT;
    else if (rZoomIn.hit (x, y))  id = ID_ZOOM_IN;
    else if (rZoomFit.hit (x, y)) id = ID_ZOOM_FIT;
    else if (rBack.hit (x, y))    id = ID_BACK;
    else if (rOffsetZero.hit (x, y)) id = ID_OFFSET_ZERO;
    else if (rGridChk.hit (x, y)) id = ID_GRID;
    else if (rNumChk.hit (x, y))  id = ID_NUM;
    else if (rBpmUp.hit (x, y))   id = ID_BPM_UP;
    else if (rBpmDown.hit (x, y)) id = ID_BPM_DOWN;
    else if (rTimeSig.hit (x, y)) id = ID_TIMESIG;

    if (id != m_hotId)
    {
        m_hotId = id;
        m_dirty = true;
    }
}

void X11View::onScroll (int x, int y, int dir, unsigned state, bool horizontal)
{
    // 使用指南铺满整块面板：滚轮在这里【什么都不做】，也【绝不能】把它关掉 ——
    // 指南是固定的一屏文字，用户却习惯往下滚一滚看看还有没有，一滚就关 =
    // 用户报的「刚进去就没了」。原来这里没有判断，滚轮会偷偷把视野滚走，
    // 等用户点一下关掉指南，波形已经不在原来的位置了。
    // 关闭只认鼠标点击（见 onButtonPress）。
    if (m_helpVisible)
        return;

    // 拍号弹层同理：滚轮【只吞不关】—— 也不许漏到下面把波形视野滚走。
    if (m_tsPopupVisible)
        return;

    if (m_browserOpen)
    {
        browserScroll (dir);
        m_dirty = true;
        return;
    }

    if (!m_backend || !m_backend->hasAudio ())
        return;

    // BPM 区域滚轮微调
    if (rBpmBox.hit (x, y) || rBpmUp.hit (x, y) || rBpmDown.hit (x, y))
    {
        float bpm = m_backend->gridBPM ();
        if (bpm <= 0.0f) bpm = m_tl.tempoValid ? m_tl.bpm : 120.0f;
        bpm += (state & ShiftMask) ? dir * 5.0f : dir * 1.0f;
        if (bpm < 20.0f)  bpm = 20.0f;
        if (bpm > 400.0f) bpm = 400.0f;
        m_backend->setGridBPM (bpm);
        m_dirty = true;
        return;
    }

    if ((state & ControlMask) || (state & Mod1Mask))
    {
        zoomBy (dir > 0 ? 0.8 : 1.25, m_backend->positionSec ());
    }
    else
    {
        // 滚轮平移 = 用户在主动看别处 → 暂停自动跟随 2 秒。
        // 纵向滚轮（Button4/5）：向上 = 往更早看（与旧版一致）。
        // 横向滚轮（Button6/7）：往更晚看 —— 与 Windows 端 WM_MOUSEHWHEEL 同向。
        markUserScrolling ();
        m_viewStart += horizontal ? dir * m_viewSpan * 0.1
                                  : -dir * m_viewSpan * 0.1;
    }

    clampView ();
    m_dirty = true;
}

void X11View::actionFor (int id)
{
    switch (id)
    {
        case ID_OPEN:
            browserOpen ();
            break;
        case ID_ZOOM_OUT:
            zoomBy (1.25, m_backend ? m_backend->positionSec () : 0.0);
            break;
        case ID_ZOOM_IN:
            zoomBy (0.8, m_backend ? m_backend->positionSec () : 0.0);
            break;
        case ID_ZOOM_FIT:
            zoomFit ();
            break;
        case ID_BACK:
            if (m_backend && m_backend->hasAudio () && m_tl.playheadValid)
            {
                // ⚠ 必须带上起始偏移：谱面 0 秒 = 音频 offset 秒。
                //   旧代码写的是 seekTo (m_tl.playheadSec)，漏了这个偏移 ——
                //   点一次就把两条播放头按偏移量错开，恰好和这个按钮
                //   「修复分家」的职责相反。（macOS 端一直是带偏移的。）
                const double target = m_tl.playheadSec + m_backend->offsetSec ();
                m_backend->seekTo (target);
                centerViewOn (target);      // 视野也回到播放位置

                // 点这个按钮 = 「我要看播放头」，所以立刻恢复自动跟随 ——
                // 否则刚滚过波形的人点了按钮还要再等 2 秒才跟，等于白点。
                // （macOS / Windows 端同样处理，三端一致。）
                m_userScrolling = false;
                m_lastUserScrollAt = 0.0;

                // 记下「刚刚手动对齐过」：若 3 秒内又发现错位，说明是跟随失效而非
                // 一次性偏差 → 徽标升级提示 + 落一条日志。
                m_lastBackAt = nowSec ();
                m_followFail = false;
            }
            break;
        case ID_OFFSET_ZERO:
            // 「归零」：把起始偏移一键清零。
            // 为什么要它：改偏移的唯一入口是「Ctrl/Alt + 在波形上拖动」，一旦手滑
            // 拖到很大的值（或只想回到初始状态），就只能反向拖回去 —— 可能要拖好
            // 几个屏。用户实测点名要。
            if (m_backend)
            {
                m_backend->setOffsetSec (0.0f);

                // 归零会让音频跳回「谱面位置 + 0」，播放头可能一下跑到画面外 ——
                // 那种情况就把它带回画面（本来就在画面里则什么都不做，别抢用户
                // 正在看的视野）。与 macOS 端 offsetZero: 的处理一致。
                if (m_tl.playheadValid)
                {
                    const double tgt = m_tl.playheadSec;   // 偏移已归零 ⇒ 音频位置 = 谱面位置
                    if (tgt < m_viewStart || tgt > m_viewStart + m_viewSpan)
                        centerViewOn (tgt);
                }
            }
            break;
        case ID_HELP:
            toggleHelp ();
            break;
        case ID_UPDATE:
            toggleUpdatePopup ();
            break;
        case ID_GRID:
            m_showGrid = !m_showGrid;
            break;
        case ID_NUM:
            m_showNumbers = !m_showNumbers;
            break;
        case ID_BPM_BOX:
            // 点数字框恢复「自动（跟随谱面/默认 120）」
            if (m_backend)
                m_backend->setGridBPM (0.0f);
            break;
        case ID_BPM_UP:
        case ID_BPM_DOWN:
            if (m_backend)
            {
                float bpm = m_backend->gridBPM ();
                if (bpm <= 0.0f) bpm = m_tl.tempoValid ? m_tl.bpm : 120.0f;
                bpm += (id == ID_BPM_UP) ? 1.0f : -1.0f;
                if (bpm < 20.0f)  bpm = 20.0f;
                if (bpm > 400.0f) bpm = 400.0f;
                m_backend->setGridBPM (bpm);
            }
            break;
        case ID_TIMESIG:
            m_timeSigIndex = (m_timeSigIndex + 1) % kTimeSigCount;
            if (m_backend)
            {
                m_backend->setGridBeatsPerBar (kTimeSigs[m_timeSigIndex].beats);
                m_backend->setGridBeatDenominator (kTimeSigs[m_timeSigIndex].denom);
            }
            break;
        default:
            break;
    }
}

void X11View::zoomBy (double factor, double centerSec)
{
    // ⭐ 缩放也算「用户在看别处」：否则点「放大 / 缩小」按钮（它们不经过滚轮）
    //    时播放头会被挤出画面，紧接着被自动跟随拽回去 → 画面抽搐。
    //    放在这里就不漏任何缩放入口。
    markUserScrolling ();

    const double oldSpan = m_viewSpan;
    m_viewSpan *= factor;
    if (m_viewSpan < 0.05)   m_viewSpan = 0.05;
    if (m_viewSpan > 3600.0) m_viewSpan = 3600.0;
    m_viewStart = centerSec - (centerSec - m_viewStart) * (m_viewSpan / oldSpan);
    clampView ();
}

void X11View::zoomFit ()
{
    if (!m_backend)
        return;
    markUserScrolling ();
    const double dur = m_backend->durationSec ();
    const double lo  = viewMinSec ();
    m_viewStart = (dur > 0.0) ? lo : 0.0;
    m_viewSpan  = (dur > 0.0) ? (dur - lo) : 8.0;
}

// 视野左界：负偏移时第 1 小节（起始偏移处）在音频 0 秒左侧，视野必须能滚过去，
// 否则「调完偏移看不到第 1 小节」。负区没有波形（空底），网格/拍号条照画。
double X11View::viewMinSec () const
{
    if (!m_backend) return 0.0;
    const double off = static_cast<double> (m_backend->offsetSec ());
    return (off < 0.0) ? off : 0.0;
}

void X11View::clampView ()
{
    const double dur = m_backend ? m_backend->durationSec () : 0.0;
    if (dur <= 0.0) { m_viewStart = 0.0; return; }
    const double lo = viewMinSec ();
    if (m_viewStart < lo)
        m_viewStart = lo;
    if (m_viewStart + m_viewSpan > dur)
        m_viewStart = dur - m_viewSpan;
    if (m_viewStart < lo)
        m_viewStart = lo;
}

// 把视野挪到 sec 处 —— 播放头落在画面 25% 的位置（与 macOS / Windows 端同一规则）。
// 「回到播放头」除了重新对齐，还要把画面也带回去：只对齐不挪视野，用户会看到
// 「提示已对齐，但画面里什么都没有」，比不对齐还困惑。
void X11View::centerViewOn (double sec)
{
    const double dur = m_backend ? m_backend->durationSec () : 0.0;
    if (m_viewSpan <= 0.0)
        return;
    if (dur > 0.0 && m_viewSpan >= dur)
        return;                 // 全览：整段都在画面里，无需滚动
    m_viewStart = sec - m_viewSpan * 0.25;
    clampView ();
}

//------------------------------------------------------------------------------
// 视野自动跟随（与 macOS / Windows 端同一套规则 —— 改这里就要改那两端）
//------------------------------------------------------------------------------
void X11View::markUserScrolling ()
{
    m_userScrolling = true;
    m_lastUserScrollAt = nowSec ();
}

// 用户停手 2 秒后自动恢复跟随。
// ⚠️ 旧版（macOS 端曾踩过）一旦置 true 就永久停跟随，用户滚一下之后播放头就再也
//    不跟了；这里必须有超时恢复。
void X11View::recoverAutoFollow (double now)
{
    if (!m_userScrolling)
        return;
    if (m_dragging)             // 还在拖，别打断
        return;
    if ((now - m_lastUserScrollAt) >= kUserScrollHoldSec)
        m_userScrolling = false;
}

// 让视野跟随播放头（audioSec = 播放头在【音频时间轴】上的位置）。
//
// 【反抽搐设计 · 定稿规则】画面**永远不会把播放头「拽」回来**，只有一条规则：
//   · 用户正在手动操作（m_userScrolling）→ 完全不干预，播放头允许呆在画面之外。
//     旧版曾加过「播放头完全跑出画面就强制拉回」，于是用户往左拖、画面被拽回右，
//     来回拉锯 —— 视觉上就是抽搐。
//   · 播放头远在画面之外（用户把视野拖到别处看）→ 什么都不做。想回来看播放头
//     就点「回到播放头」—— 该按钮存在就是为了这件事，比偷偷自动跳转可预期。
//   · 唯一例外 allowJump：**宿主自己**把播放头挪了（点小节 / 循环回卷 / 拖播放
//     头）。这种跳变若不让画面跟过去，用户会「找不到播放头」，所以允许跟随。
//     allowJump 由 runLoop 用「相邻两帧的谱面位置差」判定，见 kHostJumpSec。
//
// ⚠️ 本端过去**根本没有这个函数** —— 用户实测「回到播放头之后播放头直接就跑到
//    画面外面去了」，根因就是 m_viewStart 只被用户操作和「回到播放头」改过。
bool X11View::followPlayheadTo (double audioSec, bool allowJump)
{
    if (!m_followScroll)
        return false;
    if (m_dragging || m_helpVisible || m_tsPopupVisible || m_browserOpen)
        return false;
    if (!(m_viewSpan > 0.0))
        return false;

    // ① 用户在看别处 → 不干预（宿主主动跳转时例外）
    if (m_userScrolling && !allowJump)
        return false;

    const double before = m_viewStart;
    const double v0 = m_viewStart;
    const double v1 = v0 + m_viewSpan;
    const double margin = m_viewSpan * 0.25;   // 播放头离边缘多远开始滚

    // ② 远在画面之外、且不是宿主跳转 → 不追。这是「不抢用户视野」的关键一条。
    //    容差取一个整屏：极端放大时播放头两帧之间就能移动大半屏，容差太小会漏跟。
    if (!allowJump && (audioSec < v0 - m_viewSpan || audioSec > v1 + m_viewSpan))
        return false;

    // ③ 播放头落在画面左侧（循环回卷 / 向前跳转）→ 对到 25% 处，让它重新可见
    if (audioSec < v0 || audioSec > v1 - margin)
    {
        m_viewStart = audioSec - margin;
        clampView ();
    }

    return m_viewStart != before;
}

void X11View::syncTimeSigFromBackend ()
{
    if (!m_backend)
        return;
    const int beats = m_backend->gridBeatsPerBar ();
    const int denom = m_backend->gridBeatDenominator ();
    for (int i = 0; i < kTimeSigCount; ++i)
    {
        if (kTimeSigs[i].beats == beats && kTimeSigs[i].denom == denom)
        {
            m_timeSigIndex = i;
            return;
        }
    }
    // 后端里的组合不在列表里（理论上不会）：保持默认项，不猜。
}

// 新载入音频的默认视野：放大到「前几小节」，从起始偏移处开始看，而不是整曲全览
// （全览时波峰糊成一片，看不清鼓点）。与 macOS / Windows 端同一套。
// ⚠️ 这段规则被 afterLoad（用户换文件）和 restoreViewState（后端里没存过视野）
//    两处共用，所以单独成函数 —— 写两份必然漂移。
void X11View::applyDefaultView ()
{
    const double dur = m_backend->durationSec ();
    const double lo  = viewMinSec ();
    const double total = dur - lo;
    if (dur > 0.0 && total <= kDefaultViewSpanSec)
    {
        m_viewStart = lo;                    // 本来就短，直接全览
        m_viewSpan  = total;
    }
    else
    {
        m_viewSpan  = kDefaultViewSpanSec;
        m_viewStart = m_backend->offsetSec ();
        clampView ();
    }
}

// ⭐ 视图重建后把后端里存的视野读回来。
// 用户实测：「把插件界面关掉再打开，波形变成全曲全览了，而不是之前放大的那一段」。
// 根因：关掉编辑器只销毁视图，后端（Processor）还活着 —— 视野是用户的操作结果，
// 跟 BPM 一样必须存在后端里，重建视图时回读。
void X11View::restoreViewState ()
{
    if (!m_backend || !m_backend->hasAudio ())
        return;

    double vs = 0.0, span = 0.0;
    m_backend->getViewState (vs, span);
    if (span > 0.0)
    {
        m_viewSpan  = span;
        m_viewStart = vs;
        clampView ();
    }
    else
    {
        applyDefaultView ();   // 后端里没存过（或刚换过音频）→ 默认视野
    }

    // 记成「已回存」，免得 runLoop 第一帧把同一份值再写一遍。
    m_pushedViewStart = m_viewStart;
    m_pushedViewSpan  = m_viewSpan;
    m_dirty = true;
}

void X11View::afterLoad ()
{
    if (!m_backend || !m_backend->hasAudio ())
        return;

    applyDefaultView ();
    m_browserOpen = false;

    // 换了文件 = 换了一条时间轴：上一首的播放头位置不能拿来判断「宿主跳变」，
    // 否则新文件头一帧就会被误判成一次巨大的跳变。用户的手动滚动状态也一并清掉
    // （新文件进来算是「重新开始看」）。与 macOS / Windows 端同一处理。
    m_hasPrevPlayhead = false;
    m_userScrolling = false;
    m_dirty = true;
}

//------------------------------------------------------------------------------
// 文件浏览器（自绘，零依赖；避免依赖 GTK/zenity）
//------------------------------------------------------------------------------
void X11View::browserOpen ()
{
    std::string dir;
    if (!m_browserDir.empty ())
        dir = m_browserDir;
    else
    {
        const char* home = ::getenv ("HOME");
        dir = (home && *home) ? home : "/";
    }
    browserEnter (dir);
    m_browserOpen = true;
    m_dirty = true;
}

void X11View::browserEnter (const std::string& path)
{
    DIR* d = ::opendir (path.c_str ());
    if (!d)
        return;

    m_browserDir = path;
    m_entries.clear ();
    m_browserScroll = 0;

    struct dirent* e = nullptr;
    while ((e = ::readdir (d)) != nullptr)
    {
        const std::string name = e->d_name;
        if (name == ".")
            continue;
        if (name == "..")
            continue;

        std::string full = path;
        if (!full.empty () && full.back () != '/')
            full.push_back ('/');
        full += name;

        struct stat st {};
        if (::stat (full.c_str (), &st) != 0)
            continue;

        const bool isDir = S_ISDIR (st.st_mode);
        if (isDir || isAudioFile (name))
            m_entries.push_back ({ name, isDir });
    }
    ::closedir (d);

    std::sort (m_entries.begin (), m_entries.end (),
               [] (const Entry& a, const Entry& b) {
                   if (a.isDir != b.isDir)
                       return a.isDir;          // 目录在前
                   return a.name < b.name;
               });
}

void X11View::browserScroll (int dir)
{
    const int maxScroll = std::max (0, static_cast<int> (m_entries.size ()) - 15);
    m_browserScroll = std::max (0, std::min (maxScroll, m_browserScroll - dir));
}

void X11View::browserClick (int x, int y)
{
    (void) x;

    // 顶部按钮条：y < 26
    if (y < 26)
    {
        if (x >= 8 && x < 88)                    // 上级目录
        {
            if (m_browserDir.size () > 1)
            {
                std::string up = m_browserDir;
                if (up.back () == '/')
                    up.pop_back ();
                const size_t slash = up.find_last_of ('/');
                up = (slash == std::string::npos || slash == 0) ? "/" : up.substr (0, slash);
                browserEnter (up);
            }
        }
        else if (x >= 96 && x < 150)             // 取消
        {
            m_browserOpen = false;
        }
        return;
    }

    const int rowH = 22;
    const int firstY = 30;
    const int index = m_browserScroll + (y - firstY) / rowH;
    if (index < 0 || index >= static_cast<int> (m_entries.size ()))
        return;

    const Entry& e = m_entries[static_cast<size_t> (index)];
    std::string full = m_browserDir;
    if (!full.empty () && full.back () != '/')
        full.push_back ('/');
    full += e.name;

    if (e.isDir)
    {
        browserEnter (full);
    }
    else if (m_backend)
    {
        m_backend->loadFile (full);
        afterLoad ();
    }
}

void X11View::drawBrowser (XftDraw* xd)
{
    fillRect (m_pixmap, Rect { 0, 0, m_w, m_h }, px (CBg));

    const Rect rUp   { 8,   4, 80, 20 };
    const Rect rCanc { 96,  4, 54, 20 };
    button (xd, rUp,   "↑ 上级", ID_BROWSER_UP);
    button (xd, rCanc, "取消",   ID_BROWSER_CANCEL);

    // 当前目录（过长时截断显示尾部）
    {
        std::string shown = m_browserDir;
        if (shown.size () > 40)
            shown = "…" + shown.substr (shown.size () - 40);
        drawText (xd, 158, 18, shown.c_str (), xc (CTextDim), m_fontSmall);
    }

    const int rowH = 22;
    const int firstY = 30;
    const int maxRows = (m_h - firstY - 6) / rowH;

    for (int i = 0; i < maxRows; ++i)
    {
        const int idx = m_browserScroll + i;
        if (idx < 0 || idx >= static_cast<int> (m_entries.size ()))
            break;

        const Entry& e = m_entries[static_cast<size_t> (idx)];
        const Rect row { 8, firstY + i * rowH, m_w - 16, rowH - 2 };

        fillRect (m_pixmap, row, px (CWhite));
        frameRect (m_pixmap, row, px (CBtnEdge));

        const std::string label = (e.isDir ? "[目录] " : "        ") + e.name;
        drawText (xd, row.x + 6, row.y + 15, label.c_str (),
                  e.isDir ? xc (CText) : xc (CCheckOn), m_fontSmall);
    }

    if (m_entries.empty ())
        drawText (xd, 12, 46, "（此目录没有音频文件或子目录）", xc (CTextDim), m_fontSmall);
}

//------------------------------------------------------------------------------
// XDND（X11 拖放协议）
//------------------------------------------------------------------------------
void X11View::setupDnd ()
{
    m_aXdndAware      = ::XInternAtom (m_dpy, "XdndAware", False);
    m_aXdndEnter      = ::XInternAtom (m_dpy, "XdndEnter", False);
    m_aXdndPosition   = ::XInternAtom (m_dpy, "XdndPosition", False);
    m_aXdndStatus     = ::XInternAtom (m_dpy, "XdndStatus", False);
    m_aXdndDrop       = ::XInternAtom (m_dpy, "XdndDrop", False);
    m_aXdndLeave      = ::XInternAtom (m_dpy, "XdndLeave", False);
    m_aXdndFinished   = ::XInternAtom (m_dpy, "XdndFinished", False);
    m_aXdndSelection  = ::XInternAtom (m_dpy, "XdndSelection", False);
    m_aXdndTypeList   = ::XInternAtom (m_dpy, "XdndTypeList", False);
    m_aXdndActionCopy = ::XInternAtom (m_dpy, "XdndActionCopy", False);
    m_aTextUriList    = ::XInternAtom (m_dpy, "text/uri-list", False);

    // 声明支持 XDND 版本 5
    unsigned long version = 5;
    ::XChangeProperty (m_dpy, m_win, m_aXdndAware, XA_ATOM, 32,
                       PropModeReplace, reinterpret_cast<unsigned char*> (&version), 1);
}

void X11View::sendDndStatus (Window source, bool accept)
{
    XEvent ev {};
    ev.xclient.type = ClientMessage;
    ev.xclient.display = m_dpy;
    ev.xclient.window = source;
    ev.xclient.message_type = m_aXdndStatus;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = static_cast<long> (m_win);
    ev.xclient.data.l[1] = accept ? 1 : 0;       // bit0 = 接受
    ev.xclient.data.l[2] = 0;
    ev.xclient.data.l[3] = 0;
    ev.xclient.data.l[4] = accept ? static_cast<long> (m_aXdndActionCopy) : 0;
    ::XSendEvent (m_dpy, source, False, NoEventMask, &ev);
    ::XFlush (m_dpy);
}

void X11View::finishDnd (Window source, bool ok)
{
    XEvent ev {};
    ev.xclient.type = ClientMessage;
    ev.xclient.display = m_dpy;
    ev.xclient.window = source;
    ev.xclient.message_type = m_aXdndFinished;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = static_cast<long> (m_win);
    ev.xclient.data.l[1] = ok ? 1 : 0;
    ev.xclient.data.l[2] = ok ? static_cast<long> (m_aXdndActionCopy) : 0;
    ::XSendEvent (m_dpy, source, False, NoEventMask, &ev);
    ::XFlush (m_dpy);
}

void X11View::handleDndClientMessage (const XClientMessageEvent& cm)
{
    if (cm.message_type == m_aXdndEnter)
    {
        m_dndSource = static_cast<Window> (cm.data.l[0]);
        m_dndPending = false;
        return;
    }

    if (cm.message_type == m_aXdndPosition)
    {
        if (m_dndSource)
            sendDndStatus (m_dndSource, true);
        return;
    }

    if (cm.message_type == m_aXdndLeave)
    {
        m_dndSource = 0;
        m_dndPending = false;
        return;
    }

    if (cm.message_type == m_aXdndDrop)
    {
        const Time t = static_cast<Time> (cm.data.l[2]);
        if (!m_dndSource)
            return;

        m_dndPending = true;
        // 请求 uri-list：selection = XdndSelection, target = text/uri-list,
        // property 用 XdndSelection（XDND 惯例）
        ::XConvertSelection (m_dpy, m_aXdndSelection, m_aTextUriList,
                             m_aXdndSelection, m_win, t);
        ::XFlush (m_dpy);
    }
}

void X11View::handleSelectionNotify (const XSelectionEvent& se)
{
    if (se.property == None)
    {
        if (m_dndPending && m_dndSource)
        {
            finishDnd (m_dndSource, false);
            m_dndSource = 0;
            m_dndPending = false;
        }
        return;
    }

    Atom type = None;
    int format = 0;
    unsigned long nitems = 0, bytesAfter = 0;
    unsigned char* data = nullptr;

    if (::XGetWindowProperty (m_dpy, m_win, se.property, 0, 65536, False,
                              AnyPropertyType, &type, &format, &nitems, &bytesAfter,
                              &data) != Success || !data)
    {
        if (m_dndPending && m_dndSource)
        {
            finishDnd (m_dndSource, false);
            m_dndSource = 0;
            m_dndPending = false;
        }
        return;
    }

    std::string list (reinterpret_cast<char*> (data),
                      static_cast<size_t> (format == 8 ? nitems : nitems * format / 8));
    ::XFree (data);

    std::string first;
    {
        const size_t nl = list.find_first_of ("\r\n");
        first = (nl == std::string::npos) ? list : list.substr (0, nl);
    }

    bool ok = false;
    if (!first.empty () && m_backend)
    {
        const std::string path = uriToPath (first);
        if (m_backend->loadFile (path))
        {
            afterLoad ();
            ok = true;
        }
    }

    if (m_dndSource)
    {
        finishDnd (m_dndSource, ok);
        m_dndSource = 0;
    }
    m_dndPending = false;
    m_dirty = true;
}

//------------------------------------------------------------------------------
// PlugView：VST3 侧接口实现
//------------------------------------------------------------------------------
PlugView::PlugView (Backend* backend, BackendResolver resolver)
    : m_backend (backend), m_resolver (resolver)
{
    if (!m_backend && m_resolver)
        m_backend = m_resolver ();
}

tresult PLUGIN_API PlugView::queryInterface (const Steinberg::TUID _iid, void** obj)
{
    if (!obj)
        return Steinberg::kInvalidArgument;
    *obj = nullptr;

    if (Steinberg::FUnknownPrivate::iidEqual (_iid, Steinberg::FUnknown::iid) ||
        Steinberg::FUnknownPrivate::iidEqual (_iid, IPlugView::iid))
    {
        *obj = static_cast<IPlugView*> (this);
        addRef ();
        return Steinberg::kResultOk;
    }
    return Steinberg::kNoInterface;
}

tresult PLUGIN_API PlugView::isPlatformTypeSupported (FIDString type)
{
    if (type && std::strcmp (type, Steinberg::kPlatformTypeX11EmbedWindowID) == 0)
        return Steinberg::kResultTrue;
    return Steinberg::kResultFalse;
}

tresult PLUGIN_API PlugView::attached (void* parent, FIDString type)
{
    if (!parent || !type || std::strcmp (type, Steinberg::kPlatformTypeX11EmbedWindowID) != 0)
        return Steinberg::kResultFalse;

    if (!m_backend && m_resolver)
        m_backend = m_resolver ();

    const Window parentWin = static_cast<Window> (reinterpret_cast<uintptr_t> (parent));

    X11View* v = new X11View (m_backend);
    if (!v->create (parentWin, kPanelW, kPanelH))
    {
        delete v;
        return Steinberg::kResultFalse;
    }
    m_view = v;
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::removed ()
{
    if (m_view)
    {
        delete static_cast<X11View*> (m_view);
        m_view = nullptr;
    }
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::onWheel (float distance)
{
    // X11 上滚轮事件由窗口自己处理（Button4/5）；这里作为兜底
    (void) distance;
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::onKeyDown (char16 key, int16 keyCode, int16 modifiers)
{
    (void) key; (void) keyCode; (void) modifiers;
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::onKeyUp (char16 key, int16 keyCode, int16 modifiers)
{
    (void) key; (void) keyCode; (void) modifiers;
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::getSize (ViewRect* size)
{
    if (!size)
        return Steinberg::kInvalidArgument;
    size->left = 0;
    size->top = 0;
    // ⭐ 视图已经建好时【如实汇报当前尺寸】（与 Windows / macOS 端一致）。
    if (m_view)
    {
        const X11View* v = static_cast<const X11View*> (m_view);
        size->right  = v->panelW ();
        size->bottom = v->panelH ();
    }
    else
    {
        size->right  = kPanelW;
        size->bottom = kPanelH;
    }
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::onSize (ViewRect* newSize)
{
    if (m_view && newSize)
        static_cast<X11View*> (m_view)->resize (newSize->right - newSize->left,
                                                newSize->bottom - newSize->top);
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::onFocus (Steinberg::TBool state)
{
    (void) state;
    return Steinberg::kResultOk;
}

tresult PLUGIN_API PlugView::setFrame (IPlugFrame* frame)
{
    m_frame = frame;
    return Steinberg::kResultOk;
}

// 按 VST3 规范回答「本视图支持缩放」（旧版返回 false = 固定尺寸）。
// 波形区随宽度自适应，面板窄到 340 也仍然排得下 —— 见 layoutAll()。
// ⚠️ MuseScore 4.x 忽略本函数且把窗口 min/max 钉成同一个值，所以别据此对外
//    承诺「可以拖窗口边缘」；真正能改尺寸的途径只有 IPlugFrame::resizeView()。
tresult PLUGIN_API PlugView::canResize ()
{
    return Steinberg::kResultTrue;
}

tresult PLUGIN_API PlugView::checkSizeConstraint (ViewRect* rect)
{
    if (rect)
    {
        // 与 create() / resize() 用同一套钳制范围，别两处各写一份。
        int w = rect->right - rect->left;
        int h = rect->bottom - rect->top;
        if (w < kPanelWMin) w = kPanelWMin;
        if (h < kPanelHMin) h = kPanelHMin;
        if (w > kPanelWMax) w = kPanelWMax;
        if (h > kPanelHMax) h = kPanelHMax;
        rect->right  = rect->left + w;
        rect->bottom = rect->top  + h;
    }
    return Steinberg::kResultOk;
}

} // namespace ap
