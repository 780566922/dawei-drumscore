//==============================================================================
// update.h — 检测更新（三端共用：版本号比较、Release JSON 解析、资产选择、SHA-256）
//
// 纯 C++17，不依赖任何平台框架：macOS / Windows / Linux 的界面层各自负责
// 发 HTTP 请求与安装，但「怎么比较版本、怎么从 Release JSON 里取下载地址、
// 校验下载文件」三端共用这一份，免得同一语义写三遍写歪。
// 参考屏幕绘制工具的做法：GitHub releases API + releases/latest 重定向
// 双路兜底；下载走公共镜像前缀再直连；逐段比较版本号。
//==============================================================================
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ap {
namespace update {

inline constexpr const char* kRepoSlug        = "780566922/dawei-drumscore";
inline constexpr const char* kReleasesPageUrl = "https://github.com/780566922/dawei-drumscore/releases";
inline constexpr const char* kLatestApiUrl    = "https://api.github.com/repos/780566922/dawei-drumscore/releases/latest";
inline constexpr const char* kLatestRedirectUrl = "https://github.com/780566922/dawei-drumscore/releases/latest";
inline constexpr const char* kReleasesAtomUrl = "https://github.com/780566922/dawei-drumscore/releases.atom";

/// 下载加速前缀（与屏幕绘制工具同一批）；下载时先走镜像，再直连。
inline const std::vector<std::string>& mirrorPrefixes ()
{
    static const std::vector<std::string> v = {
        "https://gh-proxy.com/",
        "https://gh-proxy.org/",
        "https://ghfast.top/",
        "https://ghproxy.net/",
    };
    return v;
}

struct Asset
{
    std::string name;
    std::string url;
    std::string sha256;   ///< 来自 API 的 digest 字段（可能为空）
    long long   size = 0;
};

struct Release
{
    std::string        tag;
    std::string        version;   ///< 去掉 v 前缀
    std::string        htmlUrl;
    std::string        notes;     ///< Release 正文（Markdown，来自 API 的 body 字段；可能为空）
    std::vector<Asset> assets;
};

//------------------------------------------------------------------------------
// 版本号比较（逐段数字比较；缺段按 0）
//------------------------------------------------------------------------------
inline std::string normalizeVersionTag (const std::string& tag)
{
    std::string v = tag;
    while (!v.empty () && (v.front () == 'v' || v.front () == 'V')) v.erase (v.begin ());
    return v;
}

inline std::vector<int> versionParts (const std::string& raw)
{
    const std::string s = normalizeVersionTag (raw);
    std::vector<int> parts;
    int cur = 0;
    bool has = false;
    for (char ch : s)
    {
        if (ch >= '0' && ch <= '9')
        {
            cur = cur * 10 + (ch - '0');
            has = true;
        }
        else if (ch == '.')
        {
            if (!has) break;
            parts.push_back (cur);
            cur = 0;
            has = false;
        }
        else
            break;
    }
    if (has) parts.push_back (cur);
    if (parts.empty ()) parts.push_back (0);
    return parts;
}

inline bool isNewerVersion (const std::string& latest, const std::string& current)
{
    const std::vector<int> a = versionParts (latest);
    const std::vector<int> b = versionParts (current);
    const size_t n = std::max (a.size (), b.size ());
    for (size_t i = 0; i < n; ++i)
    {
        const int x = i < a.size () ? a[i] : 0;
        const int y = i < b.size () ? b[i] : 0;
        if (x != y) return x > y;
    }
    return false;
}

//------------------------------------------------------------------------------
// 极小 JSON 解析器（只为本功能服务：GitHub 的 release JSON 是标准 JSON）
//------------------------------------------------------------------------------
struct Json
{
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool        b = false;
    double      num = 0.0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;

    const Json* find (const char* key) const
    {
        if (type != Object) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
    std::string stringAt (const char* key) const
    {
        const Json* v = find (key);
        return (v && v->type == String) ? v->str : std::string ();
    }
    long long intAt (const char* key) const
    {
        const Json* v = find (key);
        return (v && v->type == Number) ? static_cast<long long> (v->num) : 0;
    }
};

class JsonParser
{
public:
    explicit JsonParser (const std::string& s) : m_s (s) {}

    bool parse (Json& out)
    {
        skipWs ();
        if (!parseValue (out, 0)) return false;
        skipWs ();
        return true;
    }

private:
    const std::string& m_s;
    size_t m_i = 0;

    void skipWs ()
    {
        while (m_i < m_s.size () && (m_s[m_i] == ' ' || m_s[m_i] == '\t'
                                     || m_s[m_i] == '\n' || m_s[m_i] == '\r'))
            ++m_i;
    }

    bool parseValue (Json& out, int depth)
    {
        if (depth > 32 || m_i >= m_s.size ()) return false;
        const char c = m_s[m_i];
        if (c == '{') return parseObject (out, depth + 1);
        if (c == '[') return parseArray (out, depth + 1);
        if (c == '"')
        {
            out.type = Json::String;
            return parseString (out.str);
        }
        if (c == 't' && m_s.compare (m_i, 4, "true") == 0)
        {
            out.type = Json::Bool; out.b = true; m_i += 4; return true;
        }
        if (c == 'f' && m_s.compare (m_i, 5, "false") == 0)
        {
            out.type = Json::Bool; out.b = false; m_i += 5; return true;
        }
        if (c == 'n' && m_s.compare (m_i, 4, "null") == 0)
        {
            out.type = Json::Null; m_i += 4; return true;
        }
        return parseNumber (out);
    }

    bool parseString (std::string& out)
    {
        if (m_i >= m_s.size () || m_s[m_i] != '"') return false;
        ++m_i;
        out.clear ();
        while (m_i < m_s.size ())
        {
            const char c = m_s[m_i++];
            if (c == '"') return true;
            if (c == '\\' && m_i < m_s.size ())
            {
                const char e = m_s[m_i++];
                switch (e)
                {
                    case 'n': out.push_back ('\n'); break;
                    case 't': out.push_back ('\t'); break;
                    case 'r': out.push_back ('\r'); break;
                    case 'b': out.push_back ('\b'); break;
                    case 'f': out.push_back ('\f'); break;
                    case 'u':
                    {
                        if (m_i + 4 <= m_s.size ())
                        {
                            unsigned cp = 0;
                            for (int k = 0; k < 4; ++k)
                            {
                                const char h = m_s[m_i + k];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= (unsigned) (h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= (unsigned) (h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= (unsigned) (h - 'A' + 10);
                            }
                            m_i += 4;
                            if (cp < 0x80) out.push_back ((char) cp);
                            else if (cp < 0x800)
                            {
                                out.push_back ((char) (0xC0 | (cp >> 6)));
                                out.push_back ((char) (0x80 | (cp & 0x3F)));
                            }
                            else
                            {
                                out.push_back ((char) (0xE0 | (cp >> 12)));
                                out.push_back ((char) (0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back ((char) (0x80 | (cp & 0x3F)));
                            }
                        }
                        break;
                    }
                    default: out.push_back (e); break;
                }
            }
            else
                out.push_back (c);
        }
        return false;
    }

    bool parseNumber (Json& out)
    {
        const size_t start = m_i;
        if (m_i < m_s.size () && (m_s[m_i] == '-' || m_s[m_i] == '+')) ++m_i;
        bool any = false;
        while (m_i < m_s.size () && ((m_s[m_i] >= '0' && m_s[m_i] <= '9')
                                     || m_s[m_i] == '.' || m_s[m_i] == 'e' || m_s[m_i] == 'E'
                                     || m_s[m_i] == '-' || m_s[m_i] == '+'))
        {
            any = true;
            ++m_i;
        }
        if (!any) return false;
        out.type = Json::Number;
        out.num = std::atof (m_s.substr (start, m_i - start).c_str ());
        return true;
    }

    bool parseArray (Json& out, int depth)
    {
        out.type = Json::Array;
        ++m_i;   // [
        skipWs ();
        if (m_i < m_s.size () && m_s[m_i] == ']') { ++m_i; return true; }
        while (m_i < m_s.size ())
        {
            Json v;
            if (!parseValue (v, depth)) return false;
            out.arr.push_back (std::move (v));
            skipWs ();
            if (m_i < m_s.size () && m_s[m_i] == ',') { ++m_i; skipWs (); continue; }
            if (m_i < m_s.size () && m_s[m_i] == ']') { ++m_i; return true; }
            return false;
        }
        return false;
    }

    bool parseObject (Json& out, int depth)
    {
        out.type = Json::Object;
        ++m_i;   // {
        skipWs ();
        if (m_i < m_s.size () && m_s[m_i] == '}') { ++m_i; return true; }
        while (m_i < m_s.size ())
        {
            skipWs ();
            std::string key;
            if (!parseString (key)) return false;
            skipWs ();
            if (m_i >= m_s.size () || m_s[m_i] != ':') return false;
            ++m_i;
            skipWs ();
            Json v;
            if (!parseValue (v, depth)) return false;
            out.obj.push_back ({ std::move (key), std::move (v) });
            skipWs ();
            if (m_i < m_s.size () && m_s[m_i] == ',') { ++m_i; continue; }
            if (m_i < m_s.size () && m_s[m_i] == '}') { ++m_i; return true; }
            return false;
        }
        return false;
    }
};

/// 解析 GitHub「releases/latest」的 JSON → Release；格式不对返回 false。
inline bool parseLatestRelease (const std::string& json, Release& out)
{
    out = Release ();
    Json root;
    JsonParser p (json);
    if (!p.parse (root)) return false;
    const Json* tagNode = root.find ("tag_name");
    if (!tagNode || tagNode->type != Json::String) return false;
    out.tag = tagNode->str;
    while (!out.tag.empty () && (out.tag.back () == ' ' || out.tag.back () == '\n'))
        out.tag.pop_back ();
    if (out.tag.empty ()) return false;
    out.version = normalizeVersionTag (out.tag);

    out.htmlUrl = root.stringAt ("html_url");
    if (out.htmlUrl.empty ())
        out.htmlUrl = std::string (kReleasesPageUrl) + "/tag/" + out.tag;
    out.notes = root.stringAt ("body");

    const Json* assets = root.find ("assets");
    if (assets && assets->type == Json::Array)
    {
        for (const Json& a : assets->arr)
        {
            if (a.type != Json::Object) continue;
            Asset x;
            x.name = a.stringAt ("name");
            x.url  = a.stringAt ("browser_download_url");
            if (x.name.empty () || x.url.empty ()) continue;
            x.size = a.intAt ("size");
            const std::string digest = a.stringAt ("digest");
            if (digest.compare (0, 7, "sha256:") == 0)
                x.sha256 = digest.substr (7);
            out.assets.push_back (std::move (x));
        }
    }
    return true;
}

/// 把 GitHub Release 的 Markdown 正文整理成适合更新弹层展示的纯文本：
///   · 只取「更新内容」部分：遇到「安装 / 下载 / Installation」分节标题即截断
///     （那些是安装说明，弹层里已经有按钮和提示，不必重复占篇幅）
///   · 去掉 Markdown 记号：# 标题、** 加粗、行内代码反引号、--- 分隔线；
///     列表项 "- / * / +" 换成 "• "
///   · 连续空行压成一个；超过 maxChars 字节时在 UTF-8 字符边界截断并加「…」
/// 纯函数、无平台依赖：三端界面与验证器共用同一份。
inline std::string releaseNotesPlain (const std::string& body, size_t maxChars = 2000)
{
    auto trim = [] (const std::string& x) -> std::string
    {
        size_t a = 0, b = x.size ();
        while (a < b && (x[a] == ' ' || x[a] == '\t')) ++a;
        while (b > a && (x[b - 1] == ' ' || x[b - 1] == '\t')) --b;
        return x.substr (a, b - a);
    };

    std::vector<std::string> lines;
    bool stop = false;
    size_t pos = 0;
    while (pos <= body.size () && !stop)
    {
        size_t nl = body.find ('\n', pos);
        if (nl == std::string::npos) nl = body.size ();
        std::string line = body.substr (pos, nl - pos);
        pos = nl + 1;
        if (!line.empty () && line.back () == '\r') line.pop_back ();
        line = trim (line);

        if (line.empty ())
        {
            if (!lines.empty () && !lines.back ().empty ()) lines.push_back (std::string ());
            continue;
        }

        if (line[0] == '#')
        {
            size_t k = 0;
            while (k < line.size () && line[k] == '#') ++k;
            const std::string head = trim (line.substr (k));
            if (head.find ("安装") != std::string::npos
                || head.find ("下载") != std::string::npos
                || head.find ("Install") != std::string::npos
                || head.find ("Download") != std::string::npos)
            {
                stop = true;
                break;
            }
            line = head;
        }
        else if (line.size () >= 2
                 && (line[0] == '-' || line[0] == '*' || line[0] == '+')
                 && (line[1] == ' ' || line[1] == '\t'))
        {
            line = "• " + trim (line.substr (2));
        }
        else if (line == "---" || line == "***" || line == "___")
        {
            continue;
        }

        std::string clean;
        clean.reserve (line.size ());
        for (size_t i = 0; i < line.size (); ++i)
        {
            if (line[i] == '*' && i + 1 < line.size () && line[i + 1] == '*') { ++i; continue; }
            if (line[i] == '`') continue;
            clean.push_back (line[i]);
        }
        clean = trim (clean);
        if (!clean.empty ())
            lines.push_back (clean);
        else if (!lines.empty () && !lines.back ().empty ())
            lines.push_back (std::string ());
    }
    while (!lines.empty () && lines.back ().empty ()) lines.pop_back ();

    std::string text;
    for (size_t i = 0; i < lines.size (); ++i)
    {
        if (i) text.push_back ('\n');
        text += lines[i];
    }

    if (maxChars > 0 && text.size () > maxChars)
    {
        size_t cut = maxChars;
        while (cut > 0 && ((unsigned char) text[cut] & 0xC0) == 0x80) --cut;   // 不切断 UTF-8 字符
        text.resize (cut);
        while (!text.empty () && (text.back () == ' ' || text.back () == '\n'
                                  || text.back () == '\t'))
            text.pop_back ();
        text += "…";
    }
    return text;
}

inline void appendUtf8Char (std::string& out, unsigned cp)
{
    if (cp < 0x80) out.push_back ((char) cp);
    else if (cp < 0x800)
    {
        out.push_back ((char) (0xC0 | (cp >> 6)));
        out.push_back ((char) (0x80 | (cp & 0x3F)));
    }
    else if (cp < 0x10000)
    {
        out.push_back ((char) (0xE0 | (cp >> 12)));
        out.push_back ((char) (0x80 | ((cp >> 6) & 0x3F)));
        out.push_back ((char) (0x80 | (cp & 0x3F)));
    }
    else
    {
        out.push_back ((char) (0xF0 | (cp >> 18)));
        out.push_back ((char) (0x80 | ((cp >> 12) & 0x3F)));
        out.push_back ((char) (0x80 | ((cp >> 6) & 0x3F)));
        out.push_back ((char) (0x80 | (cp & 0x3F)));
    }
}

/// XML/HTML 实体解码（&lt; &gt; &amp; &quot; &apos; &#39; &nbsp; 以及十进制/十六进制数字实体）。
inline std::string unescapeXmlEntities (const std::string& s)
{
    std::string out;
    out.reserve (s.size ());
    for (size_t i = 0; i < s.size ();)
    {
        if (s[i] != '&') { out.push_back (s[i++]); continue; }
        const size_t semi = s.find (';', i + 1);
        if (semi == std::string::npos || semi - i > 10) { out.push_back (s[i++]); continue; }
        const std::string ent = s.substr (i + 1, semi - i - 1);
        if (ent == "lt") out.push_back ('<');
        else if (ent == "gt") out.push_back ('>');
        else if (ent == "amp") out.push_back ('&');
        else if (ent == "quot") out.push_back ('"');
        else if (ent == "apos") out.push_back ('\'');
        else if (ent == "nbsp") out.push_back (' ');
        else if (!ent.empty () && ent[0] == '#')
        {
            unsigned cp = 0;
            bool ok = false;
            if (ent.size () > 1 && (ent[1] == 'x' || ent[1] == 'X'))
            {
                ok = true;
                for (size_t k = 2; k < ent.size () && ok; ++k)
                {
                    const char h = (char) std::tolower ((unsigned char) ent[k]);
                    if (h >= '0' && h <= '9') cp = cp * 16 + (unsigned) (h - '0');
                    else if (h >= 'a' && h <= 'f') cp = cp * 16 + (unsigned) (h - 'a' + 10);
                    else ok = false;
                }
            }
            else
            {
                ok = true;
                for (size_t k = 1; k < ent.size () && ok; ++k)
                {
                    const char d = ent[k];
                    if (d >= '0' && d <= '9') cp = cp * 10 + (unsigned) (d - '0');
                    else ok = false;
                }
            }
            if (ok && cp > 0 && cp <= 0x10FFFF) appendUtf8Char (out, cp);
            else out.append (s, i, semi - i + 1);
        }
        else
        {
            out.append (s, i, semi - i + 1);
            i = semi + 1;
            continue;
        }
        i = semi + 1;
    }
    return out;
}

/// GitHub releases.atom 的 <content type="html"> 是转义后的 HTML；把它转成
/// 与 releaseNotesPlain() 同一套约定的轻量 Markdown（h1-6 → "## "、li → "- "、
/// br/p/div/li 收尾换行、其余标签去掉），再交给 releaseNotesPlain() 统一整理。
inline std::string htmlToLightMarkdown (const std::string& html)
{
    std::string out;
    out.reserve (html.size ());
    for (size_t i = 0; i < html.size ();)
    {
        if (html[i] == '<')
        {
            const size_t gt = html.find ('>', i + 1);
            if (gt == std::string::npos) break;
            const bool closing = (i + 1 < gt && html[i + 1] == '/');
            std::string tag;
            for (size_t k = i + 1; k < gt; ++k)
            {
                const char c = html[k];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/') break;
                tag.push_back ((char) std::tolower ((unsigned char) c));
            }
            if (tag == "br")
                out.push_back ('\n');
            else if (tag.size () == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6')
            {
                if (closing) out.push_back ('\n');
                else
                {
                    if (!out.empty () && out.back () != '\n') out.push_back ('\n');
                    out += "## ";
                }
            }
            else if (tag == "li")
            {
                if (!out.empty () && out.back () != '\n') out.push_back ('\n');
                if (!closing) out += "- ";
            }
            else if (tag == "p" || tag == "div" || tag == "ul" || tag == "ol"
                     || tag == "blockquote" || tag == "tr")
            {
                if (closing) out.push_back ('\n');
                else if (!out.empty () && out.back () != '\n') out.push_back ('\n');
            }
            i = gt + 1;
            continue;
        }
        out.push_back (html[i++]);
    }
    return out;
}

/// 从 releases.atom（GitHub 的 Release 订阅源）中取指定 tag 的更新说明（轻量 Markdown）。
/// 用途：API 被限流/不可达时（走重定向兜底拿到 tag）补回更新日志 —— atom 与
/// github.com 同域、不吃 API 配额。找不到该 tag 或格式异常时返回空串。
inline std::string extractAtomReleaseNotes (const std::string& atomXml, const std::string& tag)
{
    if (atomXml.empty () || tag.empty ()) return std::string ();

    const std::string suffix = "/" + tag;
    size_t pos = 0;
    while (true)
    {
        const size_t a = atomXml.find ("<entry", pos);
        if (a == std::string::npos) break;
        const size_t b = atomXml.find ("</entry>", a);
        if (b == std::string::npos) break;
        const std::string entry = atomXml.substr (a, b - a);
        pos = b + 8;

        // 用 <id>（…/releases/tag/v1.2.9 或 …/Repository/…/v1.2.9）匹配 tag；
        // <title> 是「v1.2.9 — 摘要」，不适合精确比对。
        const size_t ia = entry.find ("<id>");
        const size_t ib = entry.find ("</id>");
        if (ia == std::string::npos || ib == std::string::npos || ib <= ia) continue;
        const std::string id = entry.substr (ia + 4, ib - ia - 4);
        if (id.size () <= suffix.size ()
            || id.compare (id.size () - suffix.size (), suffix.size (), suffix) != 0)
            continue;

        size_t ca = entry.find ("<content");
        if (ca == std::string::npos) return std::string ();
        ca = entry.find ('>', ca);
        if (ca == std::string::npos) return std::string ();
        const size_t cb = entry.find ("</content>", ca + 1);
        if (cb == std::string::npos) return std::string ();
        std::string raw = entry.substr (ca + 1, cb - ca - 1);

        const size_t cd = raw.find ("<![CDATA[");
        if (cd != std::string::npos)
        {
            const size_t ce = raw.find ("]]>", cd + 9);
            raw = (ce == std::string::npos) ? raw.substr (cd + 9)
                                            : raw.substr (cd + 9, ce - cd - 9);
        }
        else
        {
            raw = unescapeXmlEntities (raw);
        }
        return htmlToLightMarkdown (raw);
    }
    return std::string ();
}

/// 没有 API 结果时（限流 / 被墙），按 tag 直接拼出下载地址。
inline Release releaseFromTag (const std::string& tag, int platform)
{
    Release r;
    r.tag     = tag;
    r.version = normalizeVersionTag (tag);
    r.htmlUrl = std::string (kReleasesPageUrl) + "/tag/" + tag;
    return r;
}

enum Platform { kMac = 0, kWindows = 1, kLinux = 2 };

/// 这个平台该下载哪个资产（按名字约定找，找不到就退而求其次）。
inline std::string expectedAssetName (const std::string& tag, int platform, bool& ok)
{
    ok = true;
    const std::string v = normalizeVersionTag (tag);
    if (platform == kMac)     return "DaweiDrumScore-" + v + "-macOS.pkg";
    if (platform == kWindows) return "DaweiDrumScore-" + v + "-Windows-Setup.exe";
    return "DaweiDrumScore-" + v + "-Linux-x86_64.tar.gz";
}

inline bool pickUpdateAsset (const std::vector<Asset>& assets, const std::string& tag,
                             int platform, Asset& out)
{
    bool ok = false;
    const std::string want = expectedAssetName (tag, platform, ok);
    for (const Asset& a : assets)
        if (a.name == want) { out = a; return true; }
    // 名字有出入时按平台特征兜底
    for (const Asset& a : assets)
    {
        std::string n = a.name;
        for (char& ch : n) ch = (char) std::tolower ((unsigned char) ch);
        if (platform == kMac && n.find ("macos") != std::string::npos && n.size () > 4
            && n.substr (n.size () - 4) == ".pkg")
        { out = a; return true; }
        if (platform == kWindows && n.find ("windows") != std::string::npos
            && n.size () > 4 && n.substr (n.size () - 4) == ".exe")
        { out = a; return true; }
        if (platform == kLinux && n.find ("linux") != std::string::npos
            && n.size () > 7 && n.substr (n.size () - 7) == ".tar.gz")
        { out = a; return true; }
    }
    return false;
}

/// 按约定直接拼资产下载地址（API 不可用时的兜底，用于「双击下载地址」类兜底）。
inline std::string downloadUrlFor (const std::string& tag, const Asset& a)
{
    (void) tag;
    return a.url;
}

/// 下载候选地址：镜像前缀 + 原地址（原地址最后）。
inline std::vector<std::string> downloadCandidates (const std::string& url)
{
    std::vector<std::string> out;
    const std::string low = url;
    const bool isGh = low.find ("https://github.com/") == 0;
    if (isGh)
    {
        for (const std::string& p : mirrorPrefixes ())
            out.push_back (p + url);
    }
    out.push_back (url);
    return out;
}

//------------------------------------------------------------------------------
// SHA-256（校验下载文件；三端 + 验证器共用同一份实现）
//------------------------------------------------------------------------------
class Sha256
{
public:
    Sha256 () { reset (); }

    void reset ()
    {
        m_h[0] = 0x6a09e667u; m_h[1] = 0xbb67ae85u; m_h[2] = 0x3c6ef372u; m_h[3] = 0xa54ff53au;
        m_h[4] = 0x510e527fu; m_h[5] = 0x9b05688cu; m_h[6] = 0x1f83d9abu; m_h[7] = 0x5be0cd19u;
        m_len = 0;
        m_bufLen = 0;
    }

    void update (const void* data, size_t n)
    {
        const uint8_t* p = static_cast<const uint8_t*> (data);
        m_len += n;
        while (n > 0)
        {
            const size_t take = std::min (n, sizeof (m_buf) - m_bufLen);
            std::memcpy (m_buf + m_bufLen, p, take);
            m_bufLen += take;
            p += take;
            n -= take;
            if (m_bufLen == 64) { block (m_buf); m_bufLen = 0; }
        }
    }

    std::string finalHex ()
    {
        const uint64_t bits = m_len * 8;
        const uint8_t padByte = 0x80;
        update (&padByte, 1);
        uint8_t zero = 0;
        while (m_bufLen != 56) update (&zero, 1);
        uint8_t lenBuf[8];
        for (int i = 0; i < 8; ++i) lenBuf[i] = (uint8_t) (bits >> (56 - 8 * i));
        update (lenBuf, 8);

        static const char* hex = "0123456789abcdef";
        std::string out;
        out.reserve (64);
        for (int i = 0; i < 8; ++i)
        {
            for (int j = 3; j >= 0; --j)
            {
                const uint8_t byte = (uint8_t) (m_h[i] >> (j * 8));
                out.push_back (hex[byte >> 4]);
                out.push_back (hex[byte & 15]);
            }
        }
        return out;
    }

private:
    uint32_t m_h[8];
    uint64_t m_len;
    uint8_t  m_buf[64];
    size_t   m_bufLen;

    static uint32_t rotr (uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

    void block (const uint8_t* b)
    {
        static const uint32_t K[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t (b[i * 4]) << 24) | (uint32_t (b[i * 4 + 1]) << 16)
                 | (uint32_t (b[i * 4 + 2]) << 8) | uint32_t (b[i * 4 + 3]);
        for (int i = 16; i < 64; ++i)
        {
            const uint32_t s0 = rotr (w[i - 15], 7) ^ rotr (w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr (w[i - 2], 17) ^ rotr (w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = m_h[0], bb = m_h[1], c = m_h[2], d = m_h[3];
        uint32_t e = m_h[4], f = m_h[5], g = m_h[6], h = m_h[7];
        for (int i = 0; i < 64; ++i)
        {
            const uint32_t S1 = rotr (e, 6) ^ rotr (e, 11) ^ rotr (e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = h + S1 + ch + K[i] + w[i];
            const uint32_t S0 = rotr (a, 2) ^ rotr (a, 13) ^ rotr (a, 22);
            const uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
            const uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = bb; bb = a; a = t1 + t2;
        }
        m_h[0] += a; m_h[1] += bb; m_h[2] += c; m_h[3] += d;
        m_h[4] += e; m_h[5] += f; m_h[6] += g; m_h[7] += h;
    }
};

inline std::string sha256Hex (const std::string& data)
{
    Sha256 s;
    s.update (data.data (), data.size ());
    return s.finalHex ();
}

} // namespace update
} // namespace ap
