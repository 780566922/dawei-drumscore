//==============================================================================
// gui.h — 中文界面（AppKit 实现 VST3 IPlugView）
//
// 为什么用 AppKit 而不是 VSTGUI：
//   VSTGUI 在 vst3_public_sdk 仓库（没下载）。AppKit 是系统自带，
//   零依赖，中文显示天然支持。
//
// 界面功能：
//   - 拖拽音频文件进来（或点按钮选文件）
//   - 波形预览 + 可拖动的播放头
//   - 起始偏移滑块（核心需求：不用预先裁剪音频）
//   - 播放/停止、音量、循环
//==============================================================================
#pragma once

// 平台无关：本头文件被 aplaysdk（纯 C++）与各平台 GUI 实现共同包含。
// 平台框架（Cocoa / windows.h）由各自的实现文件自行引入，勿在此处 import，
// 否则会把 ObjC 依赖传染给 Windows 构建。
#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/gui/iplugview.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ap {

//------------------------------------------------------------------------------
// IPlugView 实现
//------------------------------------------------------------------------------
using Steinberg::tresult;
using Steinberg::FIDString;
using Steinberg::TBool;
using Steinberg::char16;
using Steinberg::int16;
using Steinberg::uint32;
using Steinberg::ViewRect;
using Steinberg::IPlugFrame;
using Steinberg::IPlugView;

//------------------------------------------------------------------------------
// 作者 B 站主页 —— 底部「♪ B 站「大伟鼓谱」· 欢迎关注…」那条粉色宣传语的跳转目标。
//
// ⭐ 三端（macOS / Windows / Linux）共用这一个常量，不要在各自的 gui 文件里
//    再各写一份 URL 字符串。本项目已经反复栽在「同一语义在三端各写一遍、
//    改的时候漏掉一端」上（见 MEMORY 铁律 9：必须逐端比对）—— 地址只此一处，
//    改地址就改这一行。
//------------------------------------------------------------------------------
inline constexpr const char* kBrandHomeUrl = "https://space.bilibili.com/65320474";

// 插件版本号（界面「检测更新」显示 / 比较用）。
// ⚠️ 改版本时与 build.sh / CMakeLists / aplaysdk.cpp / plugin.mm / make_pkg.sh 等一起改。
inline constexpr const char* kPluginVersion = "1.3.0";

//------------------------------------------------------------------------------
// 拍号变化（按小节覆盖）与共用的小节推进算法
//
// 背景：谱子里出现拍号变化时（前 8 小节 4/4、之后转 3/4），均匀网格从变化点起
// 就再也对不上谱子的小节 —— 后面所有小节线都会错位。所以网格必须「逐小节推进」：
// 每个小节用【当时生效】的拍号算自己的长度，而不是全曲一个长度。
//
// ⭐ 这套推进算法三端共用（只此一份）。以前「同一语义在三端各写一遍」已经栽过
//    一次（Win/Linux 漏加起始偏移，见 MEMORY 铁律 9），这次干脆不给自己机会。
//------------------------------------------------------------------------------
struct TimeSigChange
{
    int bar   = 1;   ///< 从第几小节（显示小节号，1 起）开始生效
    int beats = 4;   ///< 分子 N（每小节几拍）
    int denom = 4;   ///< 分母 M（以几分音符为一拍；2/4/8/16）
};

/// BPM 变化（按小节覆盖，独立于拍号变化）。
/// 语义与拍号变化一致：从第 bar 小节起生效（默认速度 = 全局 BPM，相当于
/// 「第 1 小节的初始速度」），一直持续到下一个变化点。
struct TempoChange
{
    int    bar = 1;     ///< 从第几小节（显示小节号，1 起）开始生效
    double bpm = 120.0; ///< 每分钟四分音符数
};

/// 一个小节的网格几何（时间轴与音频同一坐标系：第 1 小节起点 = 起始偏移）
struct BarMark
{
    int    bar      = 1;      ///< 显示小节号（1 起；时间轴最前面可能是 0 或负数）
    double startSec = 0.0;    ///< 小节起点（秒）
    double beatSec  = 0.5;    ///< 该小节每拍时长 = quarterSec × (4/denom)
    int    beats    = 4;
    int    denom    = 4;
    bool   changed  = false;  ///< 该小节是不是拍号变化点
    double bpm      = 120.0;  ///< 该小节生效的 BPM（含 BPM 变化点之后的沿用值）
    bool   bpmChanged = false; ///< 该小节是不是 BPM 变化点
};

/// BPM 合法区间（与全局 BPM 输入/后端钳制一致）。
inline double normalizeTempoBpm (double bpm, double fallback)
{
    return (bpm >= 20.0 && bpm <= 400.0) ? bpm : fallback;
}

/// 拍号分母只允许这几个值；其余一律回落到 fallback。
inline int normalizeBeatDenom (int denom, int fallback)
{
    return (denom == 2 || denom == 4 || denom == 8 || denom == 16) ? denom : fallback;
}

/// 拍号分子合法区间（与后端 setGridBeatsPerBar 的钳制范围一致）。
inline int normalizeBeatsPerBar (int beats, int fallback)
{
    return (beats >= 1 && beats <= 32) ? beats : fallback;
}

// 逐小节推进，生成覆盖 [minSec, maxSec] 的小节表（按 startSec 升序）。
//   · 第 1 小节起点 = offsetSec，之后每小节按【当时生效】的拍号与 BPM 各自累加；
//   · changes / bpmChanges 必须按 bar 升序（后端返回时已保证）；
//   · 第 1 小节之前（小节号 <= 0）一律用默认拍号/速度 —— 变化只可能从第 1 小节起。
// quarterSec = 一个四分音符的时长 = 60 / 全局BPM（BPM 变化点会按小节覆盖它）。
inline void buildBars (double minSec, double maxSec, double offsetSec, double quarterSec,
                       int defBeats, int defDenom,
                       const std::vector<TimeSigChange>& changes,
                       const std::vector<TempoChange>& bpmChanges,
                       std::vector<BarMark>& out)
{
    out.clear ();
    if (!(quarterSec > 0.0) || !(maxSec > minSec)) return;

    defBeats = normalizeBeatsPerBar (defBeats, 4);
    defDenom = normalizeBeatDenom (defDenom, 4);

    const double defBeatSec = quarterSec * (4.0 / static_cast<double> (defDenom));
    const double defBpm     = 60.0 / quarterSec;
    // 上限只是防御性的（视野已被钳制，正常远达不到）
    const int kGuard = 100000;

    // ---- 第 1 小节起，逐小节向后推进 ----
    int    curBeats = defBeats;
    int    curDenom = defDenom;
    double curQuarter = quarterSec;
    double curBpm     = defBpm;
    std::size_t ci  = 0;
    std::size_t bi  = 0;
    double t        = offsetSec;
    for (int n = 1; t <= maxSec && n <= kGuard; ++n)
    {
        bool changed = false;
        bool bpmChanged = false;
        // 把所有「起小节 <= 当前小节」的变化都吃掉（ci/bi 只前进，n 单调递增）
        while (ci < changes.size () && changes[ci].bar <= n)
        {
            curBeats = normalizeBeatsPerBar (changes[ci].beats, defBeats);
            curDenom = normalizeBeatDenom (changes[ci].denom, defDenom);
            if (changes[ci].bar == n) changed = true;
            ++ci;
        }
        while (bi < bpmChanges.size () && bpmChanges[bi].bar <= n)
        {
            const double b = bpmChanges[bi].bpm;
            if (b > 0.0 && b <= 1000.0)
            {
                curBpm     = b;
                curQuarter = 60.0 / b;
            }
            if (bpmChanges[bi].bar == n) bpmChanged = true;
            ++bi;
        }
        if (t >= minSec)
        {
            BarMark m;
            m.bar      = n;
            m.startSec = t;
            m.beats    = curBeats;
            m.denom    = curDenom;
            m.beatSec  = curQuarter * (4.0 / static_cast<double> (curDenom));
            m.changed  = changed;
            m.bpm      = curBpm;
            m.bpmChanged = bpmChanged;
            out.push_back (m);
        }
        // ⚠️ 即便本小节不在视野内也必须继续累加 —— 否则后面小节的起点全错
        t += curQuarter * (4.0 / static_cast<double> (curDenom)) * curBeats;
    }

    // ---- 第 1 小节之前：默认拍号/速度向前铺（小节号 0, -1, -2 …）----
    t = offsetSec;
    for (int k = 0; k >= -kGuard; --k)
    {
        t -= defBeatSec * defBeats;
        if (t < minSec) break;
        BarMark m;
        m.bar      = k;
        m.startSec = t;
        m.beats    = defBeats;
        m.denom    = defDenom;
        m.beatSec  = defBeatSec;
        m.changed  = false;
        m.bpm      = defBpm;
        m.bpmChanged = false;
        out.push_back (m);
    }

    std::sort (out.begin (), out.end (),
               [] (const BarMark& a, const BarMark& b) { return a.startSec < b.startSec; });
}

/// 兼容重载：没有 BPM 变化表（全曲一个速度）。
inline void buildBars (double minSec, double maxSec, double offsetSec, double quarterSec,
                       int defBeats, int defDenom,
                       const std::vector<TimeSigChange>& changes,
                       std::vector<BarMark>& out)
{
    static const std::vector<TempoChange> kNoTempoChanges;
    buildBars (minSec, maxSec, offsetSec, quarterSec, defBeats, defDenom,
               changes, kNoTempoChanges, out);
}


// 注意：不要显式再继承 Steinberg::FUnknown —— IPlugView 已经继承它，
// 重复继承会触发 MSVC C4584（base-class already a base-class）。
class PlugView : public IPlugView
{
public:
    // 需要操作的处理器（在 plugin.cpp 里传入）
    class Backend
    {
    public:
        virtual ~Backend () = default;
        // 从文件加载音频
        virtual bool loadFile (const std::string& path) = 0;
        virtual void unloadFile () = 0;
        virtual bool hasAudio () const = 0;
        virtual double durationSec () const = 0;
        virtual std::string currentPath () const = 0;
        virtual std::string lastError () const = 0;

        // 波形数据（峰值包络），供 GUI 绘制。
        // fromSec / toSec 限定取样区间 —— 放大后必须按可见范围重新取样，
        // 否则波峰糊成一片，看不出鼓点在哪。toSec <= fromSec 表示全曲。
        virtual void waveformPeaks (std::vector<float>& out, int buckets,
                                    double fromSec, double toSec) const = 0;

        //---- 参数（原子读写，与音频线程共享）----
        virtual void setOffsetSec (float sec) = 0;
        virtual float offsetSec () const = 0;
        virtual void setVolume (float v) = 0;
        virtual float volume () const = 0;
        virtual void setPlaying (bool b) = 0;
        virtual bool playing () const = 0;
        virtual void setLooping (bool b) = 0;
        virtual bool looping () const = 0;
        virtual void seekTo (double sec) = 0;
        virtual double positionSec () const = 0;

        //---- 小节网格 ----
        // 波形上按「每分钟几拍 + 拍号 N/M」画小节线与拍线，原点就是起始偏移，
        // 于是「网格线是否落在鼓点上」直接反映当前的谱面/音频对齐状况。
        // bpm 是每分钟「四分音符」的个数；拍号 N/M 表示每小节 N 个「M 分音符」，
        // 每拍时长 = 60/bpm × (4/M)。bpm == 0 表示自动（优先用宿主速度）。
        virtual void setGridBPM (float bpm) = 0;
        virtual float gridBPM () const = 0;
        virtual void setGridBeatsPerBar (int beats) = 0;
        virtual int gridBeatsPerBar () const = 0;
        virtual void setGridBeatDenominator (int denom) = 0;   ///< 拍号分母 M（2/4/8/16）
        virtual int gridBeatDenominator () const = 0;

        //---- 宿主时间轴 ----
        // 宿主（MuseScore）会在 ProcessContext 里附带速度、拍号和谱面位置。
        // 拿到了就能让网格自动跟随乐谱速度，并把谱面播放头画在波形上 ——
        // 一眼看出「谱面第几小节正对着音频的哪一段」。
        struct HostTimeline
        {
            bool   tempoValid = false;
            float  bpm = 0.0f;
            bool   timeSigValid = false;
            int    beatsPerBar = 0;
            int    beatDenominator = 4;
            bool   playheadValid = false;
            double playheadSec = 0.0;   ///< 谱面位置（秒，自乐谱开头算）
            bool   playing = false;
            // ProcessContext.state 的原始位图。仅用于一次性诊断：
            // 让用户实测一次就能从日志看出宿主到底填了哪些字段。
            uint32 rawState = 0;
        };
        virtual HostTimeline hostTimeline () const = 0;

        //---- 视野状态（关掉编辑器再打开必须恢复）--------------------------------
        // 编辑器视图的寿命比处理器短：宿主关界面只销毁 PlugView，重开时视图是
        // 【新建】的，里面所有控件与状态都是初值。而「用户放大到多细、正看着哪
        // 一段」和 BPM 一样是用户的操作结果，必须存在后端里 —— 不存的话重开界面
        // 就回到默认视野（用户实测：「把插件界面关掉再打开，波形变成整曲全览」）。
        //
        // spanSec <= 0 表示「还没设置过」（或换了音频文件）→ 视图自己回落到
        // 新载入的默认视野（见各端 kDefaultViewSpanSec）。
        virtual void setViewState (double startSec, double spanSec) = 0;
        virtual void getViewState (double& startSec, double& spanSec) const = 0;

        //---- 拍号变化（按小节覆盖；见上面的 TimeSigChange）------------------------
        // 和 BPM / 拍号一样属于「用户操作产生、关掉界面后仍要有意义」的状态，
        // 所以存在后端里、随乐谱一起保存（铁律 11）。
        //
        // 三个方法都给默认实现（= 「没有任何变化」）：这样各端的空后端不必为
        // 用不到的能力补三行空函数，只有真正的后端才覆盖它们。
        virtual void getTimeSigChanges (std::vector<TimeSigChange>& out) const
        {
            out.clear ();
        }
        /// 设置「从第 bar 小节起换拍号」。bar < 1 视为第 1 小节。
        virtual void setTimeSigChange (int bar, int beats, int denom)
        {
            (void) bar; (void) beats; (void) denom;
        }
        /// 取消第 bar 小节处的拍号变化（该小节改回沿用最近一次的拍号）。
        virtual void clearTimeSigChange (int bar) { (void) bar; }

        //---- BPM 变化（按小节覆盖；与拍号变化各管各的）----------------------------
        // 语义与拍号变化完全同构：全局 BPM 当作第 1 小节的初始速度，往后持续，
        // 直到某个变化点。与上方拍号三接口一样：基类默认实现 = 「没有任何变化」，
        // ⚠️ 真正的后端必须在 StableBackend 里转发（漏转发 = 静默失效，见 MEMORY 铁律 20）。
        virtual void getBpmChanges (std::vector<TempoChange>& out) const
        {
            out.clear ();
        }
        /// 设置「从第 bar 小节起改用 bpm」。
        virtual void setBpmChange (int bar, double bpm)
        {
            (void) bar; (void) bpm;
        }
        /// 取消第 bar 小节处的 BPM 变化。
        virtual void clearBpmChange (int bar) { (void) bar; }

        //---- 实时健康探针（可选实现，默认 0）------------------------------------
        // 「音频线程因抢不到播放器的锁而整块丢弃音频」的累计次数。
        //
        // 为什么需要它：音频线程的 render() 用 try_lock，抢不到就整块输出静音
        // 并 return —— 每丢一块，播放位置就永久落后宿主约一个缓冲区的时长。
        // 表现是「播放中左右拖动波形越拖越错位 / 音频发抖」，而界面上完全看不
        // 出原因。有了这个计数，界面线程就能把这个隐形故障变成一条日志。
        // 正常情况下必须恒为 0（GUI 扫波形已改走不可变快照，不再持锁）。
        virtual uint64_t lockDropCount () const { return 0; }
    };

    // 后端解析器：宿主可能先 createView（此时后端还没接上）后 connect，
    // 所以在 attached 时再解析一次，拿最新的处理器实例。
    using BackendResolver = Backend* (*) ();

    PlugView (Backend* backend, BackendResolver resolver = nullptr);

    // 视图若还挂着就把它拆掉。
    //
    // 为什么要有这一步：宿主并不保证「先 removed() 再 release()」。直接 release()
    // 时旧代码把 m_view 指向的平台视图整个漏掉 —— 在 Windows 上等于在宿主的编辑器
    // 窗口里留下一个活的子窗口，还带着 20Hz 定时器继续回调后端（处理器可能已经
    // 被销毁）。析构时补一次拆解，把这条路径关死。removed() 本身是幂等的。
    ~PlugView ()
    {
        if (m_view)
            removed ();
    }

    //---- FUnknown ----
    uint32 PLUGIN_API addRef () override { return ++m_refCount; }
    uint32 PLUGIN_API release () override
    {
        const uint32 r = --m_refCount;
        if (r == 0) delete this;
        return r;
    }
    tresult PLUGIN_API queryInterface (const Steinberg::TUID _iid, void** obj) override;

    //---- IPlugView ----
    tresult PLUGIN_API isPlatformTypeSupported (FIDString type) override;
    tresult PLUGIN_API attached (void* parent, FIDString type) override;
    tresult PLUGIN_API removed () override;
    tresult PLUGIN_API onWheel (float distance) override;
    tresult PLUGIN_API onKeyDown (char16 key, int16 keyCode, int16 modifiers) override;
    tresult PLUGIN_API onKeyUp (char16 key, int16 keyCode, int16 modifiers) override;
    tresult PLUGIN_API getSize (ViewRect* size) override;
    tresult PLUGIN_API onSize (ViewRect* newSize) override;
    tresult PLUGIN_API onFocus (Steinberg::TBool state) override;
    tresult PLUGIN_API setFrame (IPlugFrame* frame) override;
    tresult PLUGIN_API canResize () override;
    tresult PLUGIN_API checkSizeConstraint (ViewRect* rect) override;

    // 供验证器检查「视图是否真的拿到了音频后端」
    Backend* backendForTest () const { return m_backend; }

    // Windows 专用：请宿主按当前首选尺寸（含 DPI 缩放）重新调整窗口。
    // 只在 gui_win.cpp 里实现，其他平台不调用。
    void requestResizeToPreferred ();

private:
    Backend* m_backend = nullptr;
    BackendResolver m_resolver = nullptr;
    void* m_view = nullptr;   // GUIView* （ObjC 类，用 void* 跨语言边界持有）
    // 宿主回调。Windows 版用得上：DPI 缩放系数在 attached 时才确定，若与
    // getSize 之前上报的尺寸不一致，要通过 resizeView 请宿主重新调整窗口。
    // （Mac/Linux 版按规范原样存下来，但不主动请求缩放 —— 面板尺寸由宿主决定。）
    IPlugFrame* m_frame = nullptr;
    uint32 m_refCount = 0;
};

} // namespace ap
