#include "evo/screens/PlayerScreen.hpp"
#include "evo/Application.hpp"
#include "evo/PlayFmtLock.hpp"
#include "evo/services/NetworkStorageService.hpp"
#include "evo/screens/ProviderHostScreen.hpp"
#include "evo/screens/PlayerMenuScreen.hpp"
#include "evo_provider.h"
#include "evo_plugin.h"   /* #398 skip marks */
#include "evo_rmlui_bridge.h"
#include "evo_playback.h"
#include "evo_demux.h"
#include "evo_audio_out.h"
#include "evo_subtitle.h"
#include "evo_online_subs.h"
#include "evo_websub.h"
#include "evo_vdec.h"
#include "evo_perf_monitor.h"
#include "evo_toast.h"
#include "evo_feedback.h"
#include "evo_boot_log.h"
#include "evo_dovi.h"
#include "evo_error.h"   /* evo_url_sanitize */
#include "evo_pt.h"
#include "evo_data_path.h"
#include "evo_agc_runtime.h"
#include "evo_hw.h"
#include "pp_playback.h"   /* g_pp_pb.seek_discarding - the LOADING badge */
#include "evo_parallel_io.h"
#include "prospero_thumbnail.h"
#include "evo_readdir.h"   /* opendir fails EPERM in the app sandbox */
#include "cJSON.h"
#include <mutex>
#include <thread>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <dirent.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <sys/time.h>

extern evo_vdec *g_vdec;
extern AVFormatContext *play_fmt;
extern AVCodecContext *audio_ctx;
extern int perf_render_fps;
/* Bridge.cpp - reads the DEBUG OVERLAY setting for both FPS pills. */
int evo_fps_counter_enabled(void);
extern int perf_decode_fps;
extern int detected_audio_rate;
extern int evo_audio_channels;
extern char current_media_path[768];
extern double resume_base_offset_seconds;
void draw_video_frame_to_fb(uint32_t *fb, int x, int y, int max_w, int max_h);
extern pp_playback g_pp_pb;
/* Bridge.cpp - raised at open and again whenever the demux queue runs dry on a
 * network source. Both decode threads are parked for as long as it is set. */
extern volatile int pb_prebuffer_hold;
}

#include <cstdio>
#include <cctype>
#include <cstring>
#include <cmath>
#include <ctime>
#include <algorithm>

namespace evo {

static uint64_t NowMs() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<uint64_t>(tv.tv_sec) * 1000ULL + static_cast<uint64_t>(tv.tv_usec / 1000ULL);
}

/*
 * The network reader is stuck waiting on the server and the video queue has
 * run dry. The demuxer is blocked inside that read, so the rebuffer hold never
 * arms and nothing else would say why the picture stopped: on hardware
 * 2026-10-07 a server outage showed a frozen frame, silently, for a minute.
 */
static bool readerStalled() {
    evo_pio_stats_t st;
    evo_pio_get_stats(&st);
    /* A seek empties the queue and the new range takes seconds to start on a
     * debrid/torrent host. That is a slow seek, not a lost connection (hardware
     * 2026-10-22: 5 s and 12 s seeks, no failed chunk), so stay quiet until it
     * settles. */
    if (g_pp_pb.seek_discarding)
        return false;
    return st.active && st.stall_ms > 3000 && packet_queue_count(&video_packet_queue) < 3;
}

PlayerScreen::PlayerScreen()
    : StatefulScreen("PlayerScreen")
    , m_playerFsm(PlayerScreenState::NormalPlayback, "PlayerPresenterFSM")
{
    initPlayerStateMachine();
    /* #167: the diagnostics panel stays the way the user left it. */
    if (FILE* f = std::fopen(evo_data_path("evo_stats_hud.cfg"), "r")) {
        int on = 0;
        if (std::fscanf(f, "%d", &on) == 1) m_showStatsForNerds = (on != 0);
        std::fclose(f);
    }
}

void PlayerScreen::initPlayerStateMachine() {
    m_playerFsm
        .addState(PlayerScreenState::NormalPlayback, "NormalPlayback")
        .addState(PlayerScreenState::OsdVisible, "OsdVisible")
        .addState(PlayerScreenState::Scrubbing, "Scrubbing")
        .addState(PlayerScreenState::StatsOverlay, "StatsOverlay");

    m_playerFsm
        .addTransition(PlayerScreenState::NormalPlayback, PlayerScreenEvent::ShowOsd, PlayerScreenState::OsdVisible)
        .addTransition(PlayerScreenState::NormalPlayback, PlayerScreenEvent::StartScrub, PlayerScreenState::Scrubbing)
        .addTransition(PlayerScreenState::NormalPlayback, PlayerScreenEvent::ToggleStats, PlayerScreenState::StatsOverlay)
        .addTransition(PlayerScreenState::OsdVisible, PlayerScreenEvent::HideOsd, PlayerScreenState::NormalPlayback)
        .addTransition(PlayerScreenState::OsdVisible, PlayerScreenEvent::StartScrub, PlayerScreenState::Scrubbing)
        .addTransition(PlayerScreenState::OsdVisible, PlayerScreenEvent::ToggleStats, PlayerScreenState::StatsOverlay)
        .addTransition(PlayerScreenState::Scrubbing, PlayerScreenEvent::EndScrub, PlayerScreenState::OsdVisible)
        .addTransition(PlayerScreenState::StatsOverlay, PlayerScreenEvent::ToggleStats, PlayerScreenState::NormalPlayback)
        .addTransition(PlayerScreenState::StatsOverlay, PlayerScreenEvent::ShowOsd, PlayerScreenState::OsdVisible);
}

void PlayerScreen::toggleStatsForNerds() {
    m_showStatsForNerds = !m_showStatsForNerds;
    m_playerFsm.postEvent(PlayerScreenEvent::ToggleStats);
    if (FILE* f = std::fopen(evo_data_path("evo_stats_hud.cfg"), "w")) {
        std::fprintf(f, "%d\n", m_showStatsForNerds ? 1 : 0);
        std::fclose(f);
    }
}

/*
 * The clock subtitles are timed against: the raw audio clock when a real audio
 * track is open, otherwise the video clock, plus the resume offset - never the
 * OSD position, which reports the scrub target while the user is scrubbing and
 * would drag every cue to the scrub head instead of the picture on screen.
 */
double PlayerScreen::subtitleClockSeconds() const {
    double clock = (audio_ctx && audio_handle >= 1) ? (double)audio_clock_seconds
                                                    : evo_pb_video_clock_s();
    double pos = resume_base_offset_seconds + clock;
    return (pos < 0.0) ? 0.0 : pos;
}

namespace {

/*
 * The next episode of a plain file, where there is no media server to ask: the
 * season and episode come out of the file name (S01E02, 1x02, "Season 1 Episode
 * 2") and EVO looks for the one after it in the same folder. When the folder is
 * a season folder ("Show/Season 01") with nothing after this file, the next
 * season's folder is tried. The folder is read through a DirLister, so the same
 * logic serves a local path (list_directory) and a network share (see
 * find_next_network below). Any other kind of address has no next episode here.
 *
 * #401: reading names is the built-in "Episode Names" plugin's job
 * (assets/plugins/org.evo.playback.episodes): NameRules asks it, on a worker
 * thread (see EpJob), so a new naming style needs no EVO build. parse_episode
 * below stays for media-server rows, whose labels ("S01E02") come from the server.
 */
/* BEGIN next-episode-from-filename */
struct EpisodeId {
    bool ok = false;
    std::string show;   /* the name before the marker: lower case letters and digits only */
    int season = 0;
    int episode = 0;    /* the last one of a double episode (S01E01E02) */
};

std::string lower(const std::string& in)
{
    std::string out;
    for (char c : in) out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_sep(char c) { return c == ' ' || c == '.' || c == '_' || c == '-'; }

void skip_seps(const std::string& s, size_t& i)
{
    while (i < s.size() && is_sep(s[i])) ++i;
}

/* 1..maxDigits digits at s[i]: the number, with i moved past them. -1 for none, or too many. */
int read_num(const std::string& s, size_t& i, size_t maxDigits)
{
    size_t j = i;
    int v = 0;
    while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) {
        if (j - i >= maxDigits) return -1;
        v = v * 10 + (s[j] - '0');
        ++j;
    }
    if (j == i) return -1;
    i = j;
    return v;
}

EpisodeId parse_episode(const std::string& fileName)
{
    EpisodeId id;
    std::string s = lower(fileName);
    const size_t dot = s.find_last_of('.');
    if (dot != std::string::npos && s.size() - dot <= 5) s.erase(dot);   /* the extension */

    for (size_t i = 0; i < s.size(); ++i) {
        if (i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1]))) continue;   /* a marker starts a word */
        size_t j = i;
        int season = -1, ep = -1;

        if (s.compare(i, 6, "season") == 0) {                       /* Season 1 Episode 2 */
            j = i + 6;
            skip_seps(s, j);
            season = read_num(s, j, 4);
            skip_seps(s, j);
            if (season >= 0 && s.compare(j, 7, "episode") == 0) {
                j += 7;
                skip_seps(s, j);
                ep = read_num(s, j, 4);
            }
        } else if (s[i] == 's') {                                   /* S01E02, S01.E02 */
            ++j;
            season = read_num(s, j, 4);
            skip_seps(s, j);
            if (season >= 0 && j < s.size() && s[j] == 'e') {
                ++j;
                ep = read_num(s, j, 4);
                /* S01E01E02 and S01E01-E02 are two episodes in one file: the last one counts. */
                while (ep >= 0) {
                    size_t k = j;
                    if (k < s.size() && s[k] == '-') ++k;
                    if (k + 1 >= s.size() || s[k] != 'e' || !std::isdigit(static_cast<unsigned char>(s[k + 1])))
                        break;
                    ++k;
                    const int more = read_num(s, k, 4);
                    if (more < 0) break;
                    ep = more;
                    j = k;
                }
            }
        } else if (std::isdigit(static_cast<unsigned char>(s[i]))) {   /* 1x02 */
            season = read_num(s, j, 2);
            if (season >= 0 && j < s.size() && s[j] == 'x') {
                ++j;
                const size_t start = j;
                ep = read_num(s, j, 3);
                /* Two digits at least, and nothing glued on: that keeps 1920x1080 and x264 out. */
                if (ep >= 0 && (j - start < 2 || (j < s.size() && std::isalnum(static_cast<unsigned char>(s[j])))))
                    ep = -1;
            }
        }

        if (season >= 0 && ep >= 0) {
            id.ok = true;
            id.season = season;
            id.episode = ep;
            for (size_t k = 0; k < i; ++k)
                if (std::isalnum(static_cast<unsigned char>(s[k]))) id.show += s[k];
            return id;
        }
    }
    return id;
}

bool is_video_name(const std::string& name)
{
    static const char* const kExt[] = {"mkv", "mp4", "m4v", "avi", "mov", "ts", "m2ts",
                                       "mpg", "mpeg", "wmv", "webm", "flv", "ogm", "divx"};
    if (name.empty() || name[0] == '.') return false;   /* ._Show.S01E02.mkv and friends */
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string ext = lower(name.substr(dot + 1));
    for (const char* e : kExt) if (ext == e) return true;
    return false;
}

/* Lists the names (not paths) in a folder. False when it cannot be read. */
typedef std::function<bool(const std::string& dir, std::vector<std::string>& names)> DirLister;

bool is_after(const EpisodeId& a, const EpisodeId& b)
{
    return a.season != b.season ? a.season > b.season : a.episode > b.episode;
}

bool list_directory(const std::string& dir, std::vector<std::string>& names)
{
    evo_dir_t* d = evo_opendir(dir.c_str());
    if (!d) return false;
    while (const dirent* e = evo_readdir(d)) names.push_back(e->d_name);
    evo_closedir(d);
    return true;
}

std::string join_path(const std::string& dir, const std::string& name)
{
    return dir == "/" ? "/" + name : dir + "/" + name;
}

/* #401: how names are read - by the Episode Names plugin (plugin_rules()). */
struct NameRules {
    std::function<std::vector<EpisodeId>(const std::vector<std::string>&)> episodes;
    std::function<std::vector<int>(const std::vector<std::string>&)> seasons;   /* -1 = not a season folder */
};

/* The earliest episode in `dir` that comes after `cur`, from the same show;
 * with `back`, the latest one before it (#395). */
bool pick_after(const std::string& dir, const EpisodeId& cur, const DirLister& list, const NameRules& rules,
                std::string& picked, bool back = false)
{
    std::vector<std::string> all, names;
    if (!list(dir, all)) return false;
    for (const std::string& n : all)
        if (is_video_name(n)) names.push_back(n);
    const std::vector<EpisodeId> ids = rules.episodes(names);
    bool found = false;
    EpisodeId best;
    for (size_t k = 0; k < names.size() && k < ids.size(); ++k) {
        const std::string& n = names[k];
        const EpisodeId& e = ids[k];
        if (!e.ok || !(back ? is_after(cur, e) : is_after(e, cur))) continue;
        if (!cur.show.empty() && !e.show.empty() && e.show != cur.show) continue;
        const bool earlier = !found || (back ? is_after(e, best) : is_after(best, e));
        const bool sameSlot = found && !is_after(best, e) && !is_after(e, best);
        if (earlier || (sameSlot && n < picked)) {   /* two copies of one episode: name order decides */
            found = true;
            best = e;
            picked = n;
        }
    }
    return found;
}

/* `path` is absolute ("/a/b/Show.S01E01.mkv"); nextPath comes back in the same form.
 * `back`: the episode before it, from an earlier season folder if need be. */
bool find_next_path(const std::string& path, const DirLister& list, const NameRules& rules, std::string& nextPath,
                    std::string& nextTitle, bool back = false)
{
    if (path.empty() || path[0] != '/') return false;
    const size_t slash = path.find_last_of('/');
    const std::string dir = slash == 0 ? "/" : path.substr(0, slash);
    const std::string file = path.substr(slash + 1);
    const std::vector<EpisodeId> curIds = rules.episodes({file});
    if (curIds.empty() || !curIds[0].ok) return false;
    const EpisodeId cur = curIds[0];

    std::string name, nextDir = dir;
    if (!pick_after(dir, cur, list, rules, name, back)) {
        /* Show/Season 01 is finished: Show/Season 02 comes next. */
        const size_t up = dir.find_last_of('/');
        int here = -1;
        if (up != std::string::npos && up + 1 < dir.size()) {
            const std::vector<int> h = rules.seasons({dir.substr(up + 1)});
            here = h.empty() ? -1 : h[0];
        }
        if (here < 0) return false;
        const std::string parent = up == 0 ? "/" : dir.substr(0, up);
        std::vector<std::string> siblings;
        if (!list(parent, siblings)) return false;
        const std::vector<int> sns = rules.seasons(siblings);
        std::vector<std::pair<int, std::string>> later;
        for (size_t k = 0; k < siblings.size() && k < sns.size(); ++k) {
            const int sn = sns[k];
            const std::string& n = siblings[k];
            if (back ? (sn >= 0 && sn < here) : sn > here) later.emplace_back(sn, n);
        }
        std::sort(later.begin(), later.end());
        if (back) std::reverse(later.begin(), later.end());   /* the nearest earlier season first */
        bool found = false;
        for (const auto& l : later) {
            nextDir = join_path(parent, l.second);
            name.clear();
            if (pick_after(nextDir, cur, list, rules, name, back)) { found = true; break; }
        }
        if (!found) return false;
    }
    nextPath = join_path(nextDir, name);
    const size_t dot = name.find_last_of('.');
    nextTitle = dot == std::string::npos ? name : name.substr(0, dot);
    return true;
}
/* END next-episode-from-filename */

/*
 * The same for a file on a saved network share (smb:// or ftp://). The URL's path
 * is the share-side path, and NetworkStorageService lists and rebuilds URLs for it.
 * Listing opens a connection of its own and can take seconds when the server is
 * slow, so the caller does this once the file has finished rather than while it
 * streams. Fails closed: if the service does not agree that the URL's path names
 * this file, nothing is guessed.
 */
/* BEGIN next-episode-network */
std::string url_decode(const std::string& in)
{
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            out += static_cast<char>(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

/* scheme://[user:pw@]host[:port]/Some%20Path?x  ->  "/Some Path". Empty when there is none. */
std::string url_path(const std::string& url)
{
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return std::string();
    const size_t slash = url.find('/', scheme + 3);
    if (slash == std::string::npos) return std::string();
    const size_t end = url.find_first_of("?#", slash);
    return url_decode(url.substr(slash, end == std::string::npos ? std::string::npos : end - slash));
}

/* scheme://user:pw@host/... -> scheme://host/... (the share is found by host and port, not by login). */
std::string strip_userinfo(const std::string& url)
{
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return url;
    const size_t slash = url.find('/', scheme + 3);
    const size_t at = url.find('@', scheme + 3);
    if (at == std::string::npos || (slash != std::string::npos && at > slash)) return url;
    return url.substr(0, scheme + 3) + url.substr(at + 1);
}

/* The last component of a path or URL, without a trailing slash. */
std::string last_component(std::string p)
{
    while (!p.empty() && p.back() == '/') p.pop_back();
    const size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

bool find_next_network(const std::string& url, const NameRules& rules, std::string& nextUrl,
                       std::string& nextTitle, bool back = false)
{
    std::string host;
    int port = 0;
    bool ftp = false;
    if (!NetworkStorageService::parseServerUrl(strip_userinfo(url), host, port, ftp)) return false;

    NetworkStorageService& svc = NetworkStorageService::getInstance();
    const NetworkProtocol proto = ftp ? NetworkProtocol::FTP : NetworkProtocol::SMB;
    const NetworkShare* share = nullptr;
    const std::vector<NetworkShare> shares = svc.getShares();
    for (const NetworkShare& sh : shares)
        if (sh.protocol == proto && sh.port == port && lower(sh.host) == lower(host)) { share = &sh; break; }
    if (!share) return false;

    const std::string path = url_path(url);
    if (path.empty()) return false;
    if (url_path(svc.buildMediaUrl(*share, path)) != path) {
        evo_boot_log("up next: %s does not map back to its share path, not guessing", url.c_str());
        return false;
    }

    const std::string shareId = share->id;
    const DirLister list = [&svc, &shareId](const std::string& dir, std::vector<std::string>& names) {
        std::vector<BrowserEntry> entries;
        std::string err;
        if (!svc.listEntries(shareId, dir, entries, err)) return false;
        for (const BrowserEntry& e : entries) {
            const std::string n = !e.name.empty() ? e.name : last_component(url_decode(e.fullPath));
            if (!n.empty()) names.push_back(n);
        }
        return true;
    };

    std::string nextPath;
    if (!find_next_path(path, list, rules, nextPath, nextTitle, back)) return false;
    nextUrl = svc.buildMediaUrl(*share, nextPath);
    return !nextUrl.empty();
}
/* END next-episode-network */
/*
 * What the media server knows about the item on screen: its intro and credits,
 * and the episode after it. Filled by two requests when a new item starts;
 * answers for an item that is no longer playing are dropped.
 */
struct SegState {
    std::string item;
    std::vector<evo_provider_segment_t> segs;
    std::string nextId, nextTitle;
    std::string nextParent;   /* folder the next item is in (provider without next_item) */
    bool autoplayed = false;
};
SegState g_seg;

struct SegCtx { std::string item; };

void on_segments(int ok, const evo_provider_segment_t* segs, int count, void* ud)
{
    auto* c = static_cast<SegCtx*>(ud);
    if (ok && c->item == g_seg.item)
        g_seg.segs.assign(segs, segs + count);
    delete c;
}

void on_next(int ok, const char* id, const char* title, void* ud)
{
    auto* c = static_cast<SegCtx*>(ud);
    if (ok && id && c->item == g_seg.item) {
        g_seg.nextId = id;
        g_seg.nextTitle = title ? title : "";
    }
    delete c;
}

/*
 * A provider with a catalog but no next_item: read the folder the item was
 * opened from and take the episode after it. Provider ids are opaque, so the
 * order comes from the rows' own "S01E02" labels (subtitle, else title), and it
 * stays quiet unless the folder plainly holds one show's episodes: the playing
 * item must be in it and labelled, and no two rows may carry the same season and
 * episode (a mixed "recently added" shelf would).
 */
/* BEGIN next-episode-catalog */
struct SibCtx { std::string item, parent; };

EpisodeId row_episode(const evo_provider_item_t& it)
{
    const EpisodeId e = parse_episode(it.subtitle);
    return e.ok ? e : parse_episode(it.title);
}

void on_siblings(int ok, const evo_provider_item_t* items, int count, int has_more, void* ud)
{
    (void)has_more;   /* a later page only holds later episodes: a miss here just means no next */
    auto* c = static_cast<SibCtx*>(ud);
    if (ok && items && c->item == g_seg.item && g_seg.nextId.empty()) {
        EpisodeId cur;
        for (int i = 0; i < count; ++i)
            if (!items[i].is_folder && c->item == items[i].id) { cur = row_episode(items[i]); break; }
        if (cur.ok) {
            int best = -1;
            EpisodeId bestId;
            bool clash = false;
            std::vector<EpisodeId> seen;
            for (int i = 0; i < count; ++i) {
                if (items[i].is_folder || items[i].is_live) continue;
                const EpisodeId e = row_episode(items[i]);
                if (!e.ok) continue;
                for (const EpisodeId& o : seen)
                    if (o.season == e.season && o.episode == e.episode) clash = true;
                seen.push_back(e);
                if (is_after(e, cur) && (best < 0 || is_after(bestId, e))) { best = i; bestId = e; }
            }
            if (!clash && best >= 0) {
                g_seg.nextId = items[best].id;
                g_seg.nextTitle = items[best].title;
                g_seg.nextParent = c->parent;
                evo_boot_log("up next: %s -> %s (from its folder)", c->item.c_str(), g_seg.nextId.c_str());
            }
        }
    }
    delete c;
}
/* END next-episode-catalog */
/* A media server's next episode for the item playing now (not a stale one). */
bool provider_has_next(const PlaybackSource& src)
{
    return src.isProvider() && src.item_id == g_seg.item && !g_seg.nextId.empty();
}

/*
 * #267: the folder the playing file was started from. `keys` are the paths as
 * PlaybackController stores them (credentials attached, sanitised), so they
 * compare with getCurrentFilePath().
 */
struct FolderQueue {
    std::vector<std::string> paths, names, keys;
    std::string curKey;      /* file `next` was worked out for */
    int next = -1;           /* index of the entry after it, -1 for none */
    std::string doneFor;     /* file already advanced from - once per file */
    std::string seenFor;     /* the file on screen last frame (a new file clears doneFor) */
};
FolderQueue g_folder;

std::string folder_key(const std::string& path)
{
    const std::string url = NetworkStorageService::attachCredentials(path);
    char buf[4096];
    evo_url_sanitize(url.c_str(), buf, sizeof buf);
    return buf;
}

/* Index of the entry after the playing file, refreshed when the file changes. */
int folder_next(const PlaybackSource& src, const std::string& current)
{
    if (src.isProvider() || src.is_live) return -1;
    if (current != g_folder.curKey) {
        g_folder.curKey = current;
        g_folder.next = -1;
        for (size_t i = 0; i < g_folder.keys.size(); ++i) {
            if (g_folder.keys[i] == current) {
                if (i + 1 < g_folder.keys.size()) g_folder.next = static_cast<int>(i + 1);
                break;
            }
        }
    }
    return g_folder.next;
}

/* BEGIN next-file */
/*
 * #401: fn(names) on the running playback plugins (the built-in Episode Names
 * plugin answers episodes / season_folders); the first list answer wins. On a
 * worker thread only: it waits for the plugin. NULL when none answers.
 */
cJSON* plugin_name_call(const char* fn, const std::vector<std::string>& names)
{
    if (names.empty()) return nullptr;
    char ids[8][EVO_PLUGIN_ID_MAX];
    const int n = evo_plugins_list_kind("playback", ids, nullptr, 8);
    if (n <= 0) return nullptr;
    cJSON* list = cJSON_CreateArray();
    cJSON* args = cJSON_CreateArray();
    if (!list || !args) { cJSON_Delete(list); cJSON_Delete(args); return nullptr; }
    for (const std::string& name : names) cJSON_AddItemToArray(list, cJSON_CreateString(name.c_str()));
    cJSON_AddItemToArray(args, list);
    char* txt = cJSON_PrintUnformatted(args);
    cJSON_Delete(args);
    if (!txt) return nullptr;
    cJSON* got = nullptr;
    for (int i = 0; i < n && !got; ++i) {
        evo_plugin_pending_t* p = evo_plugins_call_async(ids[i], fn, txt);
        char* out = nullptr;
        char err[160];
        if (!p || !evo_plugins_pending_wait(p, 8000, &out, err, static_cast<int>(sizeof err))) continue;
        cJSON* j = cJSON_Parse(out);
        std::free(out);
        if (cJSON_IsArray(j) || (cJSON_IsObject(j) && !j->child)) got = j;   /* {} = an empty list */
        else cJSON_Delete(j);
    }
    std::free(txt);
    return got;
}

NameRules plugin_rules()
{
    NameRules r;
    r.episodes = [](const std::vector<std::string>& names) {
        std::vector<EpisodeId> out(names.size());
        cJSON* j = plugin_name_call("episodes", names);
        int i = 0;
        for (cJSON* it = j ? j->child : nullptr; it && i < static_cast<int>(out.size()); it = it->next, ++i) {
            if (!cJSON_IsObject(it)) continue;
            const cJSON* sn = cJSON_GetObjectItemCaseSensitive(it, "season");
            const cJSON* ep = cJSON_GetObjectItemCaseSensitive(it, "episode");
            const cJSON* sh = cJSON_GetObjectItemCaseSensitive(it, "show");
            if (!cJSON_IsNumber(sn) || !cJSON_IsNumber(ep)) continue;
            out[i].ok = true;
            out[i].season = sn->valueint;
            out[i].episode = ep->valueint;
            out[i].show = cJSON_IsString(sh) && sh->valuestring ? sh->valuestring : "";
        }
        cJSON_Delete(j);
        return out;
    };
    r.seasons = [](const std::vector<std::string>& names) {
        std::vector<int> out(names.size(), -1);
        cJSON* j = plugin_name_call("season_folders", names);
        int i = 0;
        for (cJSON* it = j ? j->child : nullptr; it && i < static_cast<int>(out.size()); it = it->next, ++i)
            if (cJSON_IsNumber(it) && it->valueint >= 0) out[i] = it->valueint;
        cJSON_Delete(j);
        return out;
    };
    return r;
}

/*
 * #401: the file after / before the one on screen, worked out on a worker when
 * the file starts: the plugin answers asynchronously and a network share takes
 * a moment to list, and neither may hold up a frame. By the time the file ends
 * or R1 is held the answer is usually there; until then next_file() says
 * "still looking" (-1) and the callers ask again next frame.
 */
struct EpJob {
    std::string key;
    bool done = false;
    bool episode = false;              /* the plugin read the name as an episode */
    bool next = false, prev = false;
    std::string nextPath, nextName, prevPath, prevName;
};
std::mutex g_epMu;
EpJob g_ep;                            /* under g_epMu */
unsigned g_epGen = 0;                  /* under g_epMu */
int g_epWant = 0;                      /* main thread: an R1 / L1 hold waiting for the answer */

void ep_worker(std::string cur, unsigned gen)
{
    const bool remote = cur[0] != '/';
    if (remote) std::this_thread::sleep_for(std::chrono::seconds(4));   /* let the stream open first */
    {
        std::lock_guard<std::mutex> lk(g_epMu);
        if (gen != g_epGen) return;      /* another file by now */
    }
    const NameRules rules = plugin_rules();
    EpJob r;
    r.key = cur;
    const std::string leaf = last_component(remote ? url_path(cur) : cur);
    const std::vector<EpisodeId> e = rules.episodes({leaf});
    r.episode = !e.empty() && e[0].ok;
    if (r.episode) {
        if (remote) {
            r.next = find_next_network(cur, rules, r.nextPath, r.nextName, false);
            r.prev = find_next_network(cur, rules, r.prevPath, r.prevName, true);
        } else {
            r.next = find_next_path(cur, list_directory, rules, r.nextPath, r.nextName, false);
            r.prev = find_next_path(cur, list_directory, rules, r.prevPath, r.prevName, true);
        }
    }
    r.done = true;
    evo_boot_log("up next: %s: %s, next %s, previous %s", leaf.c_str(), r.episode ? "an episode" : "not an episode",
                 r.next ? r.nextName.c_str() : "-", r.prev ? r.prevName.c_str() : "-");
    std::lock_guard<std::mutex> lk(g_epMu);
    if (gen == g_epGen) g_ep = r;
}

/* The worker's answer for `cur` (true once it is in); a new file starts one. */
bool ep_get(const std::string& cur, EpJob& out)
{
    std::lock_guard<std::mutex> lk(g_epMu);
    if (g_ep.key != cur) {
        g_ep = EpJob();
        g_ep.key = cur;
        const unsigned gen = ++g_epGen;
        std::thread(ep_worker, cur, gen).detach();
        return false;
    }
    out = g_ep;
    return g_ep.done;
}

/*
 * The file after (or, with `back`, before) the playing one: 1 found, 0 none,
 * -1 still being worked out.
 *
 * A file named like an episode is placed by its season and episode, whatever
 * order the folder lists in and however the file was started - from a folder,
 * from Recent, from Home. That is what stops it stepping back to the previous
 * episode, and why it works without a queue. Any other file (a song, a movie)
 * follows the folder queue, the browser's order.
 */
int next_file(const PlaybackSource& src, const std::string& cur, bool back = false,
              std::string* path = nullptr, std::string* name = nullptr)
{
    if (src.isProvider() || src.is_live || cur.empty()) return 0;
    EpJob j;
    if (!ep_get(cur, j)) return -1;
    if (j.episode) {
        if (!(back ? j.prev : j.next)) return 0;
        if (path) *path = back ? j.prevPath : j.nextPath;
        if (name) *name = back ? j.prevName : j.nextName;
        return 1;
    }
    const int n = folder_next(src, cur);   /* refreshes curKey for this file */
    int pick = -1;
    if (!back) {
        pick = n;
    } else {
        for (size_t i = 0; i < g_folder.keys.size(); ++i)
            if (g_folder.keys[i] == cur) { pick = static_cast<int>(i) - 1; break; }
    }
    if (pick < 0) return 0;
    if (path) *path = g_folder.paths[pick];
    if (name) *name = g_folder.names[pick];
    return 1;
}

/* A different file on screen than last frame: it may be advanced from again. */
void track_file(const std::string& cur)
{
    if (cur == g_folder.seenFor) return;
    g_folder.seenFor = cur;
    g_folder.doneFor.clear();
    g_epWant = 0;
}
/* END next-file */

/*
 * The file has finished PLAYING. evo_pb_is_eof() alone only says the demuxer
 * has read to the end: a 10 s clip is read in a second, and a network file can
 * be minutes ahead of the picture. So: read to the end, not paused, and the
 * clock has stood still for 1.5 s. Call once per frame.
 */
bool playback_finished(double pos, uint64_t now)
{
    static double lastPos = -1.0;
    static uint64_t since = 0;
    if (!evo_pb_is_eof() || evo_pb_is_paused()) {
        lastPos = -1.0;
        return false;
    }
    if (std::fabs(pos - lastPos) > 0.01) {
        lastPos = pos;
        since = now;
        return false;
    }
    return now - since >= 1500;
}

/* Start the next file. True when it was asked to start. */
template <class P>
bool start_next_file(P& playback, const PlaybackSource& src)
{
    const std::string cur = playback->getCurrentFilePath();
    if (g_folder.doneFor == cur) return false;
    std::string path, name;
    const int r = next_file(src, cur, false, &path, &name);
    if (r < 0) return false;  /* still looking: asked again next frame */
    g_folder.doneFor = cur;   /* once per file, whether or not there is a next one */
    if (r == 0) return false;
    if (!Application::getInstance().startPlaybackAsync(path, 0.0, name)) {
        toast("UP NEXT", "Could not start opening the next file");
        return false;
    }
    evo_boot_log("up next: %s", name.c_str());
    return true;
}

void start_next_episode(const PlaybackSource& src)
{
    if (!provider_has_next(src) || g_seg.autoplayed) return;
    g_seg.autoplayed = true;
    toast("UP NEXT", g_seg.nextTitle.c_str());
    std::string path = "evo://" + src.provider + "/" + g_seg.nextId;
    /* Hand the folder on, so the episode after this one can be found the same way. */
    if (!g_seg.nextParent.empty())
        ProviderHostScreen::setPlayParent(src.provider, g_seg.nextId, g_seg.nextParent);
    ProviderHostScreen::launchRecent(path.c_str(), g_seg.nextTitle.c_str(), 0.0);
}

/*
 * #395: L1 / R1 held - the previous / next episode now, without waiting for the
 * end. Next is the same one Auto Play Next would pick (a media server's next
 * episode, the next S01E02 file, else the next file in the folder). Previous
 * is the episode before it by its S01E02 name, or the file before it in the
 * folder; a media server has no "previous" to ask.
 */
constexpr uint64_t kEpisodeHoldMs = 700;
constexpr uint64_t kMenuHoldMs = 600;          /* #398: Options held -> player menu */
constexpr uint64_t kPluginTickMs = 5000;       /* #398: playback plugins' on_tick */

template <class P>
void jump_episode(P& playback, const PlaybackSource& src, int dir)
{
    const char* what = dir > 0 ? "NEXT EPISODE" : "PREVIOUS EPISODE";
    if (src.is_live) return;
    if (src.isProvider()) {
        if (dir > 0 && provider_has_next(src)) {
            g_seg.autoplayed = false;   /* a press goes even after the end started it once */
            start_next_episode(src);
        } else {
            toast(what, dir > 0 ? "No next episode" : "Not offered by this server");
        }
        return;
    }
    const std::string cur = playback->getCurrentFilePath();
    std::string path, name;
    const int r = next_file(src, cur, dir < 0, &path, &name);
    if (r < 0) {
        /* the worker is still at it: the player tick finishes the jump */
        if (!g_epWant) toast(what, "Looking for it...");
        g_epWant = dir;
        return;
    }
    g_epWant = 0;
    const bool found = r > 0;
    if (!found) {
        toast(what, dir > 0 ? "No next episode" : "No previous episode");
        return;
    }
    g_folder.doneFor = cur;   /* the end of this file must not start another one */
    if (!Application::getInstance().startPlaybackAsync(path, 0.0, name)) {
        toast(what, "Could not start opening it");
        return;
    }
    evo_boot_log("episode %s: %s -> %s", dir > 0 ? "next" : "previous", cur.c_str(), path.c_str());
    toast(what, name.c_str());
}

/*
 * #219: skip intros and credits. The stretches come from the media server when
 * it has them (g_seg.segs), else from skip plugins: the built-in "Skip From
 * Chapters" plugin (#401) reads chapter titles, AniSkip and others add more. State is per item and per stretch: the button is
 * offered once and for a few seconds, an automatic skip happens once, and
 * neither fires for a stretch the user seeked into.
 */
constexpr uint64_t kSkipShowMs = 8000;   /* how long the button stays up */
constexpr uint64_t kSkipBackMs = 8000;   /* how long Triangle still undoes an automatic skip */

struct SegFlags {
    bool seen = false, noAuto = false, handled = false;
    uint64_t shownAt = 0;
};

struct SkipState {
    std::string key;
    std::vector<evo_provider_segment_t> plug;   /* from skip plugins (#398) */
    bool plugBase = false;                      /* plugGen holds the list's gen at the item change */
    unsigned plugGen = 0;
    std::vector<SegFlags> flags;
    size_t flagsFor = 0;                        /* size of the list the flags belong to */
    bool havePrev = false;
    double prevPos = 0.0;
    int shown = -1;                             /* stretch whose button is up */
    std::string label;
    double backTo = 0.0;                        /* where an automatic skip came from */
    uint64_t backUntil = 0;
};
SkipState g_skip;

/*
 * #398: marks from skip plugins, asked by the playback watcher when the file
 * starts. The list belongs to the watcher's file, which can lag the item on
 * screen by a frame, so only a list that changed after the item did is taken.
 */
/* The file as the playback watcher names it in the media table (Application.cpp):
 * provider items by id, others without credentials or query. */
std::string watcher_path(const PlaybackSource& src)
{
    if (src.isProvider()) return "evo://" + src.provider + "/" + src.item_id;
    char safe[768];
    evo_url_sanitize(src.url.c_str(), safe, sizeof safe);
    if (std::strstr(safe, "://")) safe[std::strcspn(safe, "?#")] = 0;
    return safe;
}

void take_plugin_segments(const PlaybackSource& src)
{
    /* #401: only marks for the file on screen - and those however early they
     * came (the chapter plugin answers before the player sees the new file). */
    if (watcher_path(src) != evo_plugin_skip_owner()) return;
    evo_plugin_skip_mark_t marks[EVO_PLUGIN_SKIP_MAX];
    unsigned gen = 0;
    const int n = evo_plugin_skip_get(marks, EVO_PLUGIN_SKIP_MAX, &gen);
    if (g_skip.plugBase && gen == g_skip.plugGen) return;
    g_skip.plugBase = true;
    g_skip.plugGen = gen;
    g_skip.plug.clear();
    for (int i = 0; i < n; ++i) g_skip.plug.push_back({marks[i].kind, marks[i].start_sec, marks[i].end_sec});
    g_skip.flagsFor = static_cast<size_t>(-1);   /* a new list: fresh flags */
    if (n > 0) evo_boot_log("skip: %d mark(s) from plugins, first %.1f-%.1f", n, marks[0].start_sec, marks[0].end_sec);
}

/*
 * #398: a metadata plugin's answer for the file on screen. Like the skip
 * marks, the answer belongs to the watcher's file, so only one that changed
 * after this file started is taken.
 */
bool plugin_meta_for(const std::string& path, std::string& title, std::string& meta)
{
    static std::string s_key;
    static unsigned s_base = 0;
    static bool s_have = false;
    static evo_plugin_meta_t s_m;
    evo_plugin_meta_t cur;
    unsigned gen = 0;
    const int got = evo_plugin_meta_get(&cur, &gen);
    if (path != s_key) {
        s_key = path;
        s_base = gen;
        s_have = false;
        return false;
    }
    if (gen != s_base) {
        s_base = gen;
        s_have = got != 0;
        if (got) {
            s_m = cur;
            evo_boot_log("metadata: '%s' show='%s' year=%d S%02dE%02d", s_m.title, s_m.show, s_m.year,
                         s_m.season, s_m.episode);
        }
    }
    if (!s_have) return false;
    title = s_m.show[0] ? s_m.show : s_m.title;
    char b[256];
    if (s_m.season > 0 || s_m.episode > 0) {
        std::snprintf(b, sizeof b, "S%02dE%02d%s%s", s_m.season, s_m.episode,
                      (s_m.show[0] && s_m.title[0]) ? " \xC2\xB7 " : "", s_m.show[0] ? s_m.title : "");
        meta = b;
    } else if (s_m.year > 0) {
        std::snprintf(b, sizeof b, "%d", s_m.year);
        meta = b;
    }
    return true;
}

/* The server's stretches win, then the skip plugins' (#398; chapter titles
 * are a built-in plugin since #401). */
const std::vector<evo_provider_segment_t>& skip_segments()
{
    return !g_seg.segs.empty() ? g_seg.segs : g_skip.plug;
}

/* The stretch the playhead is inside (-1 for none). */
int active_segment(double pos)
{
    const auto& segs = skip_segments();
    for (size_t i = 0; i < segs.size(); ++i)
        if (pos >= segs[i].start_sec - 0.5 && pos < segs[i].end_sec - 1.0)
            return static_cast<int>(i);
    return -1;
}

/* What the button says for a stretch. */
const char* skip_text(const evo_provider_segment_t& sg, bool has_next)
{
    if (sg.kind == EVO_SEGMENT_INTRO) return "Skip intro";
    return has_next ? "Next episode" : "Skip credits";
}

/* Move past a stretch. True when the playhead moved within this item (so it can be undone). */
template <class P>
bool skip_past(P& playback, const PlaybackSource& src, const evo_provider_segment_t& sg)
{
    if (sg.kind == EVO_SEGMENT_OUTRO && provider_has_next(src)) {
        start_next_episode(src);
        return false;
    }
    /* #267: credits of a file in a folder - the next file, as a server's next episode. */
    if (sg.kind == EVO_SEGMENT_OUTRO && start_next_file(playback, src))
        return false;
    const double dur = playback->getDurationSeconds();
    playback->seekTo(sg.end_sec < dur - 2.0 ? sg.end_sec : dur - 1.0);
    return true;
}

/* Once per frame: note where the playhead is, raise or drop the button, run Auto. */
template <class P>
void skip_tick(P& playback, const PlaybackSource& src, uint64_t now)
{
    g_skip.shown = -1;
    if (playback->isLiveSource() || playback->isMusicMode()) return;

    const std::string key = src.isProvider() ? src.item_id : playback->getCurrentFilePath();
    if (key != g_skip.key) {
        g_skip = SkipState();
        g_skip.key = key;
    }
    take_plugin_segments(src);

    const auto& segs = skip_segments();
    if (g_skip.flagsFor != segs.size() || g_skip.flags.size() != segs.size()) {
        g_skip.flags.assign(segs.size(), SegFlags());
        g_skip.flagsFor = segs.size();
    }

    ISettingsService* st = Application::getInstance().getSettingsService();
    const SkipSegments mode = st ? st->getSkipSegments() : SkipSegments::Ask;

    /* A scrub in progress moves the playhead on purpose: judge it when it lands. */
    if (playback->isScrubbing()) return;
    const double pos = playback->getPositionSeconds();
    const bool jumped = g_skip.havePrev && (pos < g_skip.prevPos - 0.5 || pos > g_skip.prevPos + 2.5);
    g_skip.havePrev = true;
    g_skip.prevPos = pos;

    if (mode == SkipSegments::Off || segs.empty()) return;
    const int i = active_segment(pos);
    if (i < 0) return;
    SegFlags& f = g_skip.flags[i];
    const evo_provider_segment_t sg = segs[i];
    if (!f.seen) {
        f.seen = true;
        /* Playback walked into it from before: auto is fine. Seeked or resumed into it: not. */
        f.noAuto = jumped || pos > sg.start_sec + 3.0;
        f.shownAt = now;
        evo_boot_log("skip: enter %s %.1f-%.1f at %.1f via %s, mode %d, auto %s",
                     sg.kind == EVO_SEGMENT_INTRO ? "intro" : "credits", sg.start_sec, sg.end_sec, pos,
                     !g_seg.segs.empty() ? "server" : "plugin",
                     static_cast<int>(mode),
                     f.noAuto ? "no (seeked in)" : "yes");
    }
    if (f.handled) return;

    if (mode == SkipSegments::Auto) {
        if (f.noAuto) return;
        f.handled = true;
        evo_boot_log("skip: auto skip past %.1f", sg.end_sec);
        if (skip_past(playback, src, sg)) {
            g_skip.backTo = std::max(0.0, sg.start_sec);
            g_skip.backUntil = now + kSkipBackMs;
            toast("PLAYBACK", sg.kind == EVO_SEGMENT_INTRO ? "Skipped intro - press Triangle to go back"
                                                          : "Skipped credits - press Triangle to go back");
        }
        return;
    }
    /* Ask */
    if (now - f.shownAt >= kSkipShowMs) return;
    g_skip.shown = i;
    g_skip.label = skip_text(sg, provider_has_next(src) ||
                                 next_file(src, playback->getCurrentFilePath()) > 0);
}

/* Triangle: press the button, or undo an automatic skip. False = not ours. */
template <class P>
bool skip_press(P& playback, const PlaybackSource& src, uint64_t now)
{
    if (g_skip.backUntil > now) {
        g_skip.backUntil = 0;
        evo_boot_log("skip: Triangle undoes the auto skip, back to %.1f", g_skip.backTo);
        playback->seekTo(g_skip.backTo);
        toast("PLAYBACK", "Back to the start");
        return true;
    }
    const auto& segs = skip_segments();
    if (g_skip.shown < 0 || g_skip.shown >= static_cast<int>(segs.size())) return false;
    const evo_provider_segment_t sg = segs[g_skip.shown];
    g_skip.flags[g_skip.shown].handled = true;
    g_skip.shown = -1;
    evo_boot_log("skip: Triangle pressed, skipping past %.1f", sg.end_sec);
    if (skip_past(playback, src, sg))
        toast("PLAYBACK", sg.kind == EVO_SEGMENT_INTRO ? "Skipped intro" : "Skipped credits");
    return true;
}

/* Circle while the skip button is up: the viewer wants to watch this stretch.
 * The button goes for good on it, and the caller lets the OSD fade, so Circle
 * clears the picture instead of asking to stop. False = not ours. */
bool skip_dismiss()
{
    const auto& segs = skip_segments();
    if (g_skip.shown < 0 || g_skip.shown >= static_cast<int>(segs.size())) return false;
    g_skip.flags[g_skip.shown].handled = true;
    g_skip.shown = -1;
    evo_boot_log("skip: Circle dismissed the button");
    return true;
}

/* An on_tick() answer: the same commands as a menu action. The plugin's id
 * is not passed through a tick's shared callback, so the log names the kind. */
void on_plugin_tick(int ok, const char* json, const char* err, void* user)
{
    (void)err;
    (void)user;
    if (ok) applyPluginCommands(json, "playback plugin");
}

} // namespace

void applyPluginCommands(const char* json, const char* pluginId)
{
    evo_plugin_cmds_t c;
    if (!evo_plugin_cmds_parse(json, &c)) return;
    auto& app = Application::getInstance();
    auto playback = app.getPlaybackController();
    auto sm = app.getScreenManager();
    if (!playback || !playback->isActive() || app.isPlaybackStarting()) return;
    evo_boot_log("plugin commands from %s: pause=%d/%d stop=%d seek=%d:%.1f seek_by=%d:%.1f next=%d prev=%d",
                 pluginId ? pluginId : "?", c.set_pause, c.pause, c.stop, c.set_seek, c.seek,
                 c.set_seek_by, c.seek_by, c.next, c.previous);
    if (c.stop) {
        playback->stopPlayback();
        if (sm) sm->returnFromPlayback();
        return;
    }
    const PlaybackSource& src = playback->getSource();
    if (c.next || c.previous) {
        if (!playback->isLiveSource()) jump_episode(playback, src, c.next ? 1 : -1);
        return;
    }
    if ((c.set_seek || c.set_seek_by) && !playback->isLiveSource()) {
        const double dur = playback->getDurationSeconds();
        double to = c.set_seek ? c.seek : playback->getPositionSeconds() + c.seek_by;
        if (to < 0.0) to = 0.0;
        if (dur > 2.0 && to > dur - 1.0) to = dur - 1.0;
        playback->seekTo(to);
    }
    if (c.set_pause && playback->isPaused() != c.pause) playback->setPaused(c.pause);
}

void PlayerScreen::setFolderQueue(const std::vector<std::string>& paths,
                                  const std::vector<std::string>& names)
{
    g_folder = FolderQueue();
    g_folder.paths = paths;
    g_folder.names = names;
    g_folder.keys.reserve(paths.size());
    for (const std::string& p : paths) g_folder.keys.push_back(folder_key(p));
}

bool PlayerScreen::hasActiveOverlay() const {
    if (m_osdVisibilityAlpha > 0 || m_showStatsForNerds || g_skip.shown >= 0) {
        return true;
    }
    if (prospero_subtitle_enabled) {
        auto playback = Application::getInstance().getPlaybackController();
        if (playback && !playback->isMusicMode()) {
            double subPos = prospero_subtitle_position(subtitleClockSeconds());
            if (prospero_subtitle_use_external) {
                ProsperoSubtitleCue cue;
                if (prospero_subtitle_active_cue(subPos, &cue)) return true;
            } else {
                char activeSubText[PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE] = {0};
                prospero_embedded_subtitle_text_at(subPos, activeSubText, sizeof(activeSubText));
                if (activeSubText[0]) return true;
                ProsperoSubtitleImage img;
                if (prospero_embedded_subtitle_image_at(subPos, &img)) return true;
            }

            // #110: a caption in the secondary line is an overlay too.
            char secondarySubText[PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE] = {0};
            prospero_secondary_subtitle_text_at(subtitleClockSeconds(), secondarySubText,
                                                sizeof(secondarySubText));
            if (secondarySubText[0]) return true;
        }
    }
    return false;
}

void PlayerScreen::onEnter() {
    StatefulScreen::onEnter();
    m_osdVisibilityAlpha = 255;
    g_skip = SkipState();   /* #219: a file played twice offers its skip twice */
    m_controlsLastUsedMs = NowMs();
    m_playerFsm.postEvent(PlayerScreenEvent::ShowOsd);
}

void PlayerScreen::onExit() {
    StatefulScreen::onExit();
}

bool PlayerScreen::handleInput(uint32_t pressed, uint32_t held, uint32_t released) {
    (void)released;
    auto playback = Application::getInstance().getPlaybackController();
    auto screenMgr = Application::getInstance().getScreenManager();
    if (!playback) return false;

    if (pressed) {
        m_controlsLastUsedMs = NowMs();
    }

    /* #238: a Rewind/Forward double tap on the PS5 Media Remote. */
    if ((pressed & EVO_MEDIA_CHAPTER) && !playback->isLiveSource()) {
        if (playback->isScrubbing()) playback->cancelScrub();
        playback->jumpChapter((pressed & EVO_MEDIA_NEXT_CHAPTER) ? 1 : -1);
        return true;
    }

    // Scrub hold update
    playback->updateScrubHold(held);

    /* #395: L1 / R1. A press jumps a chapter when it is let go; held it goes
     * to the previous / next episode. Live TV has neither. */
    if (pressed & (PadButtons::L1 | PadButtons::R1)) {
        if (playback->isLiveSource()) return true;
        m_chapKeyDir = (pressed & PadButtons::R1) ? 1 : -1;
        m_chapKeyDownMs = NowMs();
        m_chapKeyFired = false;
        return true;
    }
    if (m_chapKeyDir != 0) {
        const uint32_t key = m_chapKeyDir > 0 ? PadButtons::R1 : PadButtons::L1;
        if (held & key) {
            if (!m_chapKeyFired && NowMs() - m_chapKeyDownMs >= kEpisodeHoldMs) {
                m_chapKeyFired = true;
                if (playback->isScrubbing()) playback->cancelScrub();
                jump_episode(playback, playback->getSource(), m_chapKeyDir);
            }
        } else {
            /* Let go. Held long enough but no frame saw it held (frames with
             * nothing new pressed may not reach this screen): the episode
             * jump happens now instead. */
            const int dir = m_chapKeyDir;
            m_chapKeyDir = 0;
            if (!m_chapKeyFired) {
                if (NowMs() - m_chapKeyDownMs >= kEpisodeHoldMs) {
                    if (playback->isScrubbing()) playback->cancelScrub();
                    jump_episode(playback, playback->getSource(), dir);
                } else {
                    playback->jumpChapter(dir);
                }
            }
            return true;
        }
    }

    /* #238: the remote's Play/Pause, Play and Pause keys are ignored
     * mid-scrub; Play/Pause and Play at the end of a file play it again from
     * the start; Play while playing and Pause while paused do nothing. The
     * rest goes through the same toggle as Cross. */
    if (pressed & EVO_MEDIA_PRESS_ONLY) {
        if (!playback->isActive() || playback->isScrubbing()) return true;
        if ((pressed & (EVO_MEDIA_PLAY_PAUSE | EVO_MEDIA_PLAY)) && evo_pb_is_eof() &&
            !playback->isLiveSource()) {
            playback->seekTo(0.0);
            playback->setPaused(false);
            return true;
        }
        const bool paused = playback->isPaused();
        if ((pressed & EVO_MEDIA_PLAY) && !paused) return true;
        if ((pressed & EVO_MEDIA_PAUSE) && paused) return true;
    }

    if (pressed & (PadButtons::Cross | EVO_MEDIA_PRESS_ONLY)) {
        uint64_t now = NowMs();
        if (now - m_lastPlayPauseToggleMs >= 150) {
            m_lastPlayPauseToggleMs = now;
            // Toggle play / pause
            playback->togglePause();
            toast("PLAYBACK", playback->isPaused() ? "PAUSED" : "RESUMED");
        }
        return true;
    }
    if (pressed & PadButtons::Circle) {
        /* With the skip button up, Circle hides it and the OSD (the press
         * above just restarted the OSD timer, so expire it). */
        if (skip_dismiss()) {
            m_controlsLastUsedMs = 0;
            return true;
        }
        // Stop playback confirmation prompt
        if (screenMgr) {
            screenMgr->navigateTo(ScreenId::ExitConfirm);
        }
        return true;
    }
    /* #398: Options. A press toggles the stats when it is let go; held it
     * opens the player menu (what playback plugins offer). Like L1/R1, a
     * frame with nothing new pressed may not reach this screen, so a long
     * hold is also judged at the release. */
    if (pressed & PadButtons::Options) {
        m_optDown = true;
        m_optDownMs = NowMs();
        m_optFired = false;
        return true;
    }
    if (m_optDown) {
        const bool longHold = NowMs() - m_optDownMs >= kMenuHoldMs;
        if (held & PadButtons::Options) {
            if (!m_optFired && longHold) {
                m_optFired = true;
                if (screenMgr) screenMgr->navigateTo(ScreenId::PlayerMenu);
            }
        } else {
            m_optDown = false;
            if (!m_optFired) {
                if (longHold) {
                    if (screenMgr) screenMgr->navigateTo(ScreenId::PlayerMenu);
                } else {
                    toggleStatsForNerds();
                    toast("STATS", m_showStatsForNerds ? "ON" : "OFF");
                }
            }
            return true;
        }
    }
    if (pressed & PadButtons::Square) {
        if (screenMgr) {
            screenMgr->navigateTo(ScreenId::MediaInfo);
        }
        return true;
    }
    if (pressed & PadButtons::Triangle) {
        /* While the skip button is up (or just after an automatic skip), Triangle is that button. */
        if (skip_press(playback, playback->getSource(), NowMs())) return true;
        /* Aspect ratio, as it has always been on this screen. */
        playback->cycleViewMode();
        toast("VIEW MODE", playback->getViewMode() == ViewMode::Fit ? "FIT" :
                           playback->getViewMode() == ViewMode::Fill ? "FILL" : "STRETCH");
        return true;
    }
    /* Live TV has no timeline: seek and chapter keys are swallowed, not sent
     * to a demuxer that has nothing behind the live edge. */
    if (playback->isLiveSource() &&
        (pressed & (PadButtons::Left | PadButtons::Right)))
        return true;
    /* #150: R3 opens the chapter list - only for a file that has chapters. */
    if (pressed & PadButtons::R3) {
        auto meta = Application::getInstance().getMediaMetadataService();
        if (meta && meta->getChapterCount() > 0 && !playback->isScrubbing() && screenMgr) {
            screenMgr->navigateTo(ScreenId::ChapterPicker);
            return true;
        }
    }
    if (pressed & PadButtons::Left) {
        playback->moveScrub(-10.0);
        return true;
    }
    if (pressed & PadButtons::Right) {
        playback->moveScrub(10.0);
        return true;
    }
    /*
     * Up toggles subtitles, Down opens the picker - the legacy binding. The
     * picker rather than a next-track cycle because cycling reopens the file
     * on every step, which on a disc rip with thirty tracks means thirty
     * reopens to reach the one you want.
     */
    if (pressed & PadButtons::Up) {
        if (!playback->isScrubbing()) {
            prospero_subtitle_toggle();
            toast("SUBTITLES", prospero_subtitle_enabled ? "ON" : "OFF");
        }
        return true;
    }
    if (pressed & PadButtons::Down) {
        if (!playback->isScrubbing() && screenMgr) {
            screenMgr->navigateTo(ScreenId::SubtitlePicker);
        }
        return true;
    }
    if (pressed & PadButtons::R2) {
        /* Audio track picker. */
        if (!playback->isScrubbing() && screenMgr) {
            screenMgr->navigateTo(ScreenId::AudioTrackPicker);
        }
        return true;
    }
    /*
     * Subtitle delay sync:
     * - Trackpad Left (click left half or swipe left) / L2: nudge -100 ms (earlier)
     * - Trackpad Right (click right half or swipe right): nudge +100 ms (later)
     */
    if (pressed & (PadButtons::TouchPadLeft | PadButtons::L2)) {
        if (!playback->isScrubbing()) {
            prospero_subtitle_nudge_delay(-100);
            evo_feedback(EVO_FB_MOVE);
            m_controlsLastUsedMs = NowMs();
        }
        return true;
    }
    if (pressed & PadButtons::TouchPadRight) {
        if (!playback->isScrubbing()) {
            prospero_subtitle_nudge_delay(+100);
            evo_feedback(EVO_FB_MOVE);
            m_controlsLastUsedMs = NowMs();
        }
        return true;
    }

    return false;
}

/* An online subtitle picked in the subtitle picker has finished downloading:
 * load it here, on the thread that draws subtitles. */
static void pumpOnlineSubtitles()
{
    int idx = -1, failed = 0;
    const char* path = evo_osubs_take_ready(&idx, &failed);
    if (failed) {
        toast("SUBTITLES", "DOWNLOAD FAILED");
        return;
    }
    if (!path)
        return;
    if (prospero_secondary_use_external)
        prospero_secondary_subtitle_select(PROSPERO_SECONDARY_NONE);
    if (prospero_subtitle_load_file_quiet(path) <= 0) {
        toast("SUBTITLES", "THAT FILE HAS NO SUBTITLES");
        return;
    }
    char lang[64];
    evo_osubs_label(idx, lang, sizeof lang);
    std::string label = lang;
    evo_osub_t meta;
    if (evo_osubs_get(idx, &meta)) {
        label += " - ";
        label += meta.source;
    }
    std::snprintf(prospero_subtitle_external_label, sizeof prospero_subtitle_external_label,
                  "%s", label.c_str());
    prospero_subtitle_use_external = 1;
    prospero_subtitle_enabled = 1;
    evo_osubs_set_active(idx);
    evo_osubs_remember(path, label.c_str());
    char msg[96];
    std::snprintf(msg, sizeof msg, "%s (ONLINE)", lang);
    toast("SUBTITLES", msg);
}

/* docs/providers/media-servers.md (web subtitles): a web-subtitle download (subtitle picker, ONLINE
 * (WEB) rows) has landed - load it here, on the thread that draws subtitles,
 * exactly like the Stremio online subs above. */
static void pumpWebSubtitles()
{
    char path[512];
    char label[96] = {0};
    const int state = evo_websub_take_ready(path, (int)sizeof path, label, (int)sizeof label);
    if (state == 0)
        return;
    if (state < 0) {
        /* the module puts the reason on its stage ("ADD YOUR OPENSUBTITLES
         * ACCOUNT IN SETTINGS", daily limit, unreachable) */
        toast("SUBTITLES", evo_websub_stage());
        return;
    }
    if (prospero_secondary_use_external)
        prospero_secondary_subtitle_select(PROSPERO_SECONDARY_NONE);
    if (prospero_subtitle_load_file_quiet(path) <= 0) {
        toast("SUBTITLES", "THAT FILE HAS NO SUBTITLES");
        return;
    }
    std::snprintf(prospero_subtitle_external_label, sizeof prospero_subtitle_external_label,
                  "%s", label[0] ? label : "WEB");
    prospero_subtitle_use_external = 1;
    prospero_subtitle_enabled = 1;
    char msg[128];
    if (evo_websub_take_was_cached())
        std::snprintf(msg, sizeof msg, "ALREADY ON DISK - %s LOADED", label[0] ? label : "SUBS");
    else
        std::snprintf(msg, sizeof msg, "%s (WEB)", label[0] ? label : "SUBTITLE");
    toast("SUBTITLES", msg);
}

void PlayerScreen::update(double deltaMs) {
    StatefulScreen::update(deltaMs);
    m_playerFsm.update(deltaMs);
    pumpOnlineSubtitles();
    pumpWebSubtitles();

    auto playback = Application::getInstance().getPlaybackController();
    if (!playback) return;

    playback->tickScrubAutoCommit();

    /*
     * The decoder gave up (repeated failures, or a hardware call that stopped
     * returning - #39). A stream the hardware refuses goes on in software from
     * the same position. Otherwise leave through the same path as STOP, so the
     * toast lands on the screen the user returns to.
     */
    if (evo_pb_decode_fatal()) {
        if (playback->retryInSoftware())
            return;
        if (!evo_vdec_native_hung())   /* the watchdog raised its own */
            toast("PLAYBACK", "Video decode failed - can't play this file");
        playback->stopPlayback();
        if (auto sm = Application::getInstance().getScreenManager())
            sm->returnFromPlayback();
        return;
    }

    uint64_t now = NowMs();

    /* #219: the skip button, or the automatic skip, for any file with intro / credits marks. */
    skip_tick(playback, playback->getSource(), now);
    if (Application::getInstance().isPlaybackStarting())
        return;

    /* #398: playback plugins get on_tick(media) every few seconds; what they
     * return (pause, stop, seek, next ...) is carried out when it arrives. */
    if (now - m_lastPluginTickMs >= kPluginTickMs) {
        m_lastPluginTickMs = now;
        if (evo_plugins_has_kind("playback")) {
            if (char* media = evo_plugin_media_json_now()) {
                std::string args = std::string("[") + media + "]";
                std::free(media);
                evo_plugins_call_kind("playback", "on_tick", args.c_str(), on_plugin_tick, nullptr);
            }
        }
    }

    /* "Up next": a media server's next episode, or (#267) the next file in the folder. */
    {
        const PlaybackSource& src = playback->getSource();
        ISettingsService* st = Application::getInstance().getSettingsService();
        const bool autoNext = st ? st->isAutoPlayNextEnabled() : true;
        const bool finished = playback_finished(playback->getPositionSeconds(), now);
        if (!src.isProvider()) {
            track_file(playback->getCurrentFilePath());
            EpJob j;
            (void)ep_get(playback->getCurrentFilePath(), j);   /* #401: start looking as the file starts */
            if (g_epWant && j.done && !src.is_live) jump_episode(playback, src, g_epWant);
        }
        if (!src.isProvider() && autoNext && finished && start_next_file(playback, src))
            return;
        if (src.isProvider() && !src.is_live && !src.item_id.empty()) {
            if (src.item_id != g_seg.item) {
                g_seg = SegState();
                g_seg.item = src.item_id;
                if (const evo_provider_t* p = evo_provider_find(src.provider.c_str())) {
                    if (p->segments) p->segments(src.item_id.c_str(), on_segments, new SegCtx{src.item_id});
                    if (p->next_item) {
                        p->next_item(src.item_id.c_str(), on_next, new SegCtx{src.item_id});
                    } else if ((p->caps & EVO_PROVIDER_CAP_CATALOG) && p->list_catalog &&
                               !(p->caps & EVO_PROVIDER_CAP_LIVE)) {
                        /* No next_item: read the folder it was opened from (see on_siblings). */
                        const std::string parent = ProviderHostScreen::playParent(src.provider, src.item_id);
                        if (!parent.empty()) {
                            auto* ctx = new SibCtx{src.item_id, parent};
                            if (p->list_catalog(parent.c_str(), 0, on_siblings, ctx) < 0)
                                delete ctx;   /* not accepted: the callback will never fire */
                        }
                    }
                }
            }
            if (autoNext && finished && !g_seg.nextId.empty())
                start_next_episode(src);
        }
    }

    /*
     * Hold the OSD up once the clip has finished.
     *
     * Nothing in the list below is true at EOF - the clock simply stops, it is
     * not "paused", and the 3.5s input timer has long expired - so the OSD
     * faded out and the screen was left showing a held last frame with no
     * indication of what had happened or what the controls were. evo_pb_is_eof()
     * stays set for as long as the finished file is open, so the OSD stays up
     * until something actually changes (a seek back clears it).
     */
    const bool ended = (evo_pb_is_eof() != 0);

    /*
     * Ask the playback engine whether it is paused, not the state machine.
     *
     * Those two disagree. A D-pad seek sets `player_paused` directly
     * (evo_demux.c) and so does restoring a subtitle track, neither of which
     * goes through the FSM - so isPaused() reported false while the picture
     * was genuinely stopped, the 3.5s input timer ran out, and the OSD faded
     * away over a paused frame with nothing on screen to say why.
     *
     * The PAUSED badge below deliberately keeps using isPaused(): the engine
     * flag is also raised for the moment a seek is in flight, and a badge that
     * blinked on every seek would be worse than one that is occasionally late.
     */
    const bool reallyPaused = (evo_pb_is_paused() != 0) || playback->isPaused();

    /* Hold the OSD active while video frames are still buffering into the
     * decoder - and while a seek is: on a network stream that is seconds of a
     * still picture that would otherwise read as frozen. */
    /* Say so once when the server stops the picture, and once when it is back.
     * Raised here rather than in the reader, which stalls long before anyone
     * can see it: the read-ahead keeps playing for half a minute. */
    const bool stalled = readerStalled();
    if (stalled && !m_stallToastShown) {
        m_stallToastShown = true;
        toast("CONNECTION LOST", "Can't get data from the server - retrying...");
    } else if (!stalled && m_stallToastShown && !pb_prebuffer_hold) {
        m_stallToastShown = false;
        toast("CONNECTION", "Reconnected - the stream is back");
    }

    const bool isBuffering = !playback->isMusicMode() &&
                             (!video_frame_loaded || g_pp_pb.seek_discarding ||
                              pb_prebuffer_hold || stalled);
    if (isBuffering) {
        m_controlsLastUsedMs = now;
    }

    bool wantsControls = playback->isMusicMode() || ended ||
                         ((now - m_controlsLastUsedMs < 3500) || reallyPaused || m_showStatsForNerds) ||
                         playback->isScrubbing() || isBuffering;

    if (playback->isScrubbing()) {
        m_playerFsm.postEvent(PlayerScreenEvent::StartScrub);
    } else if (wantsControls) {
        m_playerFsm.postEvent(PlayerScreenEvent::ShowOsd);
    } else {
        m_playerFsm.postEvent(PlayerScreenEvent::HideOsd);
    }

    // Smooth OSD fade in/out
    if (wantsControls) {
        if (m_osdVisibilityAlpha < 255) {
            m_osdVisibilityAlpha = std::min(255, m_osdVisibilityAlpha + 42);
        }
    } else {
        if (m_osdVisibilityAlpha > 0) {
            m_osdVisibilityAlpha = std::max(0, m_osdVisibilityAlpha - 28);
        }
    }
}

void PlayerScreen::feedPerformanceHud() {
    static char l_video[192], l_audio[192], l_subs[128];
    static char l_perf[160], l_queues[160], l_clocks[160];
    static char l_source[160], l_pipeline[160];

    char vcodec[48] = "NONE", acodec[48] = "NONE", alang[24] = "und";
    const char *hdrName = "SDR";
    int vw = 0, vh = 0, ach = 0, arate = detected_audio_rate;

    /* #279: play_fmt under its try-lock, released after the container name. */
    evo::PlayFmtRead fmtRead;
    AVFormatContext *play_fmt = fmtRead.get();
    if (play_fmt && video_stream_index >= 0 && video_stream_index < (int)play_fmt->nb_streams) {
        AVCodecParameters *cp = play_fmt->streams[video_stream_index]->codecpar;
        if (cp) {
            std::snprintf(vcodec, sizeof(vcodec), "%s", avcodec_get_name(cp->codec_id));
            vw = cp->width;
            vh = cp->height;
            if (evo_dovi_stream_profile(cp) > 0)                hdrName = "DOLBY VISION";
            else if (cp->color_trc == AVCOL_TRC_SMPTE2084)      hdrName = "HDR10";
            else if (cp->color_trc == AVCOL_TRC_ARIB_STD_B67)   hdrName = "HLG";
        }
    }
    if (play_fmt && audio_stream_index >= 0 && audio_stream_index < (int)play_fmt->nb_streams) {
        AVStream *st = play_fmt->streams[audio_stream_index];
        if (st && st->codecpar) {
            std::snprintf(acodec, sizeof(acodec), "%s", avcodec_get_name(st->codecpar->codec_id));
            ach = st->codecpar->ch_layout.nb_channels;
            arate = st->codecpar->sample_rate;
            const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", nullptr, 0);
            if (lang && lang->value && lang->value[0]) {
                std::snprintf(alang, sizeof(alang), "%s", lang->value);
            }
        }
    }

    const char *backend = (evo_pb_active_backend() == EVO_VDEC_BACKEND_NATIVE)
                              ? "HARDWARE" : "SOFTWARE";

    /* HDR peak mapping in effect on the last frame (Settings -> HDR PEAK) */
    char hdrBuf[64];
    {
        const int mode = evo_agc_runtime_hdr_map_mode();
        const int peak = evo_agc_runtime_get_hdr_peak();
        if (mode == 2)
            std::snprintf(hdrBuf, sizeof hdrBuf, "%s > %d NITS PER SHOT", hdrName, peak);
        else if (mode == 1)
            std::snprintf(hdrBuf, sizeof hdrBuf, "%s > %d NITS", hdrName, peak);
        else
            std::snprintf(hdrBuf, sizeof hdrBuf, "%s", hdrName);
    }
    std::snprintf(l_video, sizeof(l_video), "VIDEO  %s  %dx%d  %.3f fps  %s  %s",
                  vcodec, vw, vh, evo_pb_video_fps(), hdrBuf, backend);
    std::snprintf(l_audio, sizeof(l_audio), "AUDIO  %s  %s  %dch  %d Hz  %s",
                  acodec, alang, ach, arate, evo_pt_is_active() ? "BITSTREAM" : "PCM");

    /* Container and where it plays from: the demuxer's first name ("mov,mp4,..." reads
     * as MP4), then the provider, or LOCAL FILE. */
    char container[24] = "?";
    if (play_fmt && play_fmt->iformat && play_fmt->iformat->name) {
        const char *n = play_fmt->iformat->name;
        if (std::strstr(n, "mp4")) {
            std::snprintf(container, sizeof(container), "MP4");
        } else {
            std::snprintf(container, sizeof(container), "%.*s",
                          static_cast<int>(std::strcspn(n, ",")), n);
            for (char *c = container; *c; ++c)
                if (*c >= 'a' && *c <= 'z') *c = static_cast<char>(*c - 'a' + 'A');
        }
    }
    fmtRead.release();
    play_fmt = nullptr;
    char where[48] = "LOCAL FILE";
    if (auto pb = Application::getInstance().getPlaybackController()) {
        const PlaybackSource &srcInfo = pb->getSource();
        if (srcInfo.isProvider()) {
            std::snprintf(where, sizeof(where), "%s", srcInfo.provider.c_str());
            for (char *c = where; *c; ++c)
                if (*c >= 'a' && *c <= 'z') *c = static_cast<char>(*c - 'a' + 'A');
        }
    }
    std::snprintf(l_source, sizeof(l_source), "SOURCE  %s  /  %s", container, where);
    std::snprintf(l_subs, sizeof(l_subs), "SUBS  %s  /  %s%s",
                  prospero_subtitle_enabled ? "ON" : "OFF",
                  prospero_subtitle_use_external ? "EXTERNAL"
                      : (prospero_embedded_subtitle_stream_index >= 0 ? "EMBEDDED" : "NONE"),
                  (prospero_subtitle_enabled && prospero_secondary_subtitle_active())
                      ? "  +  2ND TRACK" : "");
    std::snprintf(l_perf, sizeof(l_perf), "RENDER %d fps  /  DECODE %d fps  /  DROPPED %llu",
                  perf_render_fps, perf_decode_fps,
                  static_cast<unsigned long long>(g_pp_pb.stats.frames_late_dropped));
    std::snprintf(l_pipeline, sizeof(l_pipeline), "UPSCALER %s  /  SMOOTH %s  /  %s",
                  evo_agc_upscale_label(), evo_agc_motion_smoothing_label(),
                  evo_hw_model_name());
    std::snprintf(l_queues, sizeof(l_queues), "QUEUES  video %d/96  audio %d/96  pcm %d  drop %llu",
                  packet_queue_count(&video_packet_queue),
                  packet_queue_count(&audio_packet_queue),
                  evo_audio_queue_count(),
                  static_cast<unsigned long long>(evo_audio_queue_drops()));
    std::snprintf(l_clocks, sizeof(l_clocks), "CLOCKS  video %.2f  audio %.2f  delta %.3f",
                  evo_pb_video_clock_s(), audio_clock_seconds,
                  evo_pb_video_clock_s() - audio_clock_seconds);

    evo_perf_snapshot_t s;
    evo_perf_monitor_get(&s);

    evo_perf_hud_t hud;
    std::memset(&hud, 0, sizeof(hud));
    hud.line_video = l_video;
    hud.line_audio = l_audio;
    hud.line_subs = l_subs;
    hud.line_perf = l_perf;
    hud.line_queues = l_queues;
    hud.line_clocks = l_clocks;
    hud.line_source = l_source;
    hud.line_pipeline = l_pipeline;
    hud.hist_len = EVO_PERF_HIST;
    hud.gpu_hist = s.gpu_hist;
    hud.ram_hist = s.ram_hist;
    hud.cpu_hist = s.cpu_hist;
    hud.gpu_pct = s.gpu_pct;
    hud.gpu_peak_pct = s.gpu_peak_pct;
    hud.ram_mb = s.ram_mb;
    hud.ram_peak_mb = s.ram_peak_mb;
    hud.ram_total_mb = s.ram_total_mb;
    hud.cpu_pct = s.cpu_pct;
    hud.cpu_peak_pct = s.cpu_peak_pct;

    evo_rmlui_update_perf_hud(&hud);
}

void PlayerScreen::render(uint32_t* framebuffer, int width, int height) {
    auto playback = Application::getInstance().getPlaybackController();
    auto metaService = Application::getInstance().getMediaMetadataService();
    if (!playback) return;

    static int s_player_screen_log = 5;
    if (s_player_screen_log > 0) {
        s_player_screen_log--;
        evo_boot_log("PlayerScreen::render fb=%p %dx%d alpha=%d rml_init=%d",
                     (void*)framebuffer, width, height, m_osdVisibilityAlpha,
                     evo_rmlui_is_initialized());
        evo_boot_log_flush();
    }

    /*
     * Both branches only matter to the CPU rasteriser. In AGC mode RmlUi draws
     * through the GPU and never reads this buffer back, so the music-mode fill
     * was 8.3 MB of stores a frame that nothing looked at -
     * draw_video_frame_to_fb has already been an empty function since the GL
     * quad took over.
     */
    if (evo_rmlui_blit_mode()) {
        if (!playback->isMusicMode()) {
            draw_video_frame_to_fb(framebuffer, 0, 0, width, height);
        } else {
            std::fill_n(framebuffer, width * height, 0xFF000000);
        }
    }

    char activeSubText[PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE] = {0};
    ProsperoSubtitleImage subImage = {};
    bool hasSubImage = false;
    if (prospero_subtitle_enabled && !playback->isMusicMode()) {
        double subPos = prospero_subtitle_position(subtitleClockSeconds());

        if (!prospero_subtitle_use_external) {
            hasSubImage = prospero_embedded_subtitle_image_at(subPos, &subImage) != 0;
        }

        if (prospero_subtitle_use_external) {
            ProsperoSubtitleCue cue;
            if (prospero_subtitle_active_cue(subPos, &cue)) {
                std::snprintf(activeSubText, sizeof(activeSubText), "%s", cue.text);
            }
        } else {
            prospero_embedded_subtitle_text_at(subPos, activeSubText, sizeof(activeSubText));
        }
    }

    // #110: the secondary line of dialogue, with its own delay applied.
    char secondarySubText[PROSPERO_EMBEDDED_SUBTITLE_TEXT_SIZE] = {0};
    if (prospero_subtitle_enabled && !playback->isMusicMode()) {
        prospero_secondary_subtitle_text_at(subtitleClockSeconds(), secondarySubText,
                                            sizeof(secondarySubText));
    }

    if (m_osdVisibilityAlpha > 0 && evo_rmlui_is_initialized()) {
        std::string titleStr, metaStr;
        /*
         * #90 / #9: a provider supplies its own title, and deriving one from
         * the source string is what put a URL with a query string on the OSD.
         * cleanMediaTitle takes the last path component and tidies it, which is
         * exactly right for /mnt/usb0/Movie.2019.mkv and exactly wrong for
         * http://host/emby/Videos/abc/stream?api_key=...
         */
        titleStr = playback->getDisplayTitle();
        if (titleStr.empty() && metaService) {
            metaService->cleanMediaTitle(playback->getCurrentFilePath(), titleStr, metaStr);
            /* #398: a metadata plugin's answer for this file, once it arrives:
             * the show (or film) on the title line, episode or year below. */
            if (plugin_meta_for(playback->getCurrentFilePath(), titleStr, metaStr)) {}
        } else if (playback->isLiveSource()) {
            metaStr = (!video_frame_loaded) ? "BUFFERING..." : "LIVE";
        }

        /*
         * A rebuffer parks both decode threads mid-playback, so the picture
         * freezes on its last frame with the title still on the OSD - which
         * reads as a hung player rather than a short link. Say which it is.
         * This overrides whatever the branches above chose: while the hold is
         * up, nothing else about the stream is the useful thing to show.
         */
        if (readerStalled())
            metaStr = "WAITING FOR THE SERVER...";
        else if (pb_prebuffer_hold)
            metaStr = "BUFFERING...";

        evo_playback_osd_params_t p;
        std::memset(&p, 0, sizeof(p));
        p.title = titleStr.empty() ? "Video Playback" : titleStr.c_str();
        p.metadata = metaStr.c_str();
        /*
         * Derived from the open stream, not assumed. These were hardcoded to
         * "1080p FHD" / "H.264 / AVC" / "60 FPS", so every file reported the
         * same thing whatever it actually was.
         */
        static char resBuf[32], codecBuf[32], fpsBuf[16];
        const char* hdrBadge = "";
        resBuf[0] = codecBuf[0] = fpsBuf[0] = '\0';

        /* #279: the stream walks below read play_fmt under its try-lock
         * (released after the secondary track's name); while a file opens
         * or closes they read nothing and the badges stay empty a frame. */
        evo::PlayFmtRead fmtRead;
        AVFormatContext* play_fmt = fmtRead.get();
        if (play_fmt && video_stream_index >= 0 &&
            video_stream_index < static_cast<int>(play_fmt->nb_streams)) {
            AVCodecParameters* cp = play_fmt->streams[video_stream_index]->codecpar;
            if (cp) {
                int vh = cp->height, vw = cp->width;
                /* Width counts too: a scope film is 1920x800 or 3840x1600,
                 * which is 1080p / 4K, not 720p / 1440p. */
                if (vh >= 2000 || vw >= 3600)      std::snprintf(resBuf, sizeof(resBuf), "4K UHD");
                else if (vh >= 1400)               std::snprintf(resBuf, sizeof(resBuf), "1440p QHD");
                else if (vh >= 1000 || vw >= 1800) std::snprintf(resBuf, sizeof(resBuf), "1080p FHD");
                else if (vh >= 700 || vw >= 1200)  std::snprintf(resBuf, sizeof(resBuf), "720p HD");
                else if (vh > 0)     std::snprintf(resBuf, sizeof(resBuf), "%dx%d", vw, vh);

                const char* cn = avcodec_get_name(cp->codec_id);
                switch (cp->codec_id) {
                    case AV_CODEC_ID_H264: cn = "H.264 / AVC";  break;
                    case AV_CODEC_ID_HEVC: cn = "H.265 / HEVC"; break;
                    case AV_CODEC_ID_VP9:  cn = "VP9";          break;
                    case AV_CODEC_ID_AV1:  cn = "AV1";          break;
                    default: break;
                }
                std::snprintf(codecBuf, sizeof(codecBuf), "%s", cn);

                if (evo_dovi_stream_profile(cp) > 0)          hdrBadge = "DOLBY VISION";
                else if (cp->color_trc == AVCOL_TRC_SMPTE2084) hdrBadge = "HDR10";
                else if (cp->color_trc == AVCOL_TRC_ARIB_STD_B67) hdrBadge = "HLG";
            }
        }

        double fps = evo_pb_video_fps();
        if (fps > 1.0)
            std::snprintf(fpsBuf, sizeof(fpsBuf), "%d FPS", static_cast<int>(fps + 0.5));

        p.res_badge   = resBuf[0]   ? resBuf   : "";
        p.hdr_badge   = hdrBadge;
        p.codec_badge = codecBuf[0] ? codecBuf : "";
        p.fps_badge   = fpsBuf[0]   ? fpsBuf   : "";
        /*
         * The two footer labels and the audio badge all told the same lie on
         * every file.
         *
         * `audio_track` and `sub_track` were never assigned at all - the
         * params are memset, so the bridge saw empty strings and printed its
         * fallbacks: "AUDIO: Stereo" over a DD+5.1 ATMOS track, and
         * "SUBS: None" on a file whose Media Info panel said subtitles were
         * Active. The badge had its own version of the same bug, treating
         * anything that was not 8 channels as stereo, so 5.1 read as STEREO.
         */
        static char audioTrackBuf[80], subTrackBuf[80];
        audioTrackBuf[0] = subTrackBuf[0] = '\0';
        const char* chLabel = "";

        if (play_fmt && audio_stream_index >= 0 &&
            audio_stream_index < static_cast<int>(play_fmt->nb_streams)) {
            AVStream* ast = play_fmt->streams[audio_stream_index];
            if (ast && ast->codecpar) {
                const int ch = ast->codecpar->ch_layout.nb_channels;
                chLabel = (ch >= 8) ? "7.1" : (ch >= 6) ? "5.1"
                        : (ch == 2) ? "Stereo" : (ch == 1) ? "Mono" : "";
                const char* an = avcodec_get_name(ast->codecpar->codec_id);
                if (chLabel[0] && an && an[0])
                    std::snprintf(audioTrackBuf, sizeof(audioTrackBuf), "%s %s", an, chLabel);
                else if (an && an[0])
                    std::snprintf(audioTrackBuf, sizeof(audioTrackBuf), "%s", an);
            }
        }

        if (prospero_subtitle_enabled) {
            if (prospero_subtitle_use_external) {
                std::snprintf(subTrackBuf, sizeof(subTrackBuf), "External SRT");
            } else if (play_fmt && prospero_embedded_subtitle_stream_index >= 0 &&
                       prospero_embedded_subtitle_stream_index <
                           static_cast<int>(play_fmt->nb_streams)) {
                AVStream* sst = play_fmt->streams[prospero_embedded_subtitle_stream_index];
                const AVDictionaryEntry* lang =
                    sst ? av_dict_get(sst->metadata, "language", nullptr, 0) : nullptr;
                std::snprintf(subTrackBuf, sizeof(subTrackBuf), "%s",
                              (lang && lang->value && lang->value[0]) ? lang->value : "On");
            }
            /* Enabled but nothing to show (no external file, no embedded
             * track): leave it empty, so the OSD says None - and hides SUBS
             * and SYNC on live TV - instead of claiming subtitles are On. */
        }

        // #110: name the secondary track next to the primary's.
        if (prospero_subtitle_enabled && prospero_secondary_subtitle_active()) {
            const char* second = "SRT";
            if (!prospero_secondary_use_external && play_fmt &&
                prospero_secondary_subtitle_stream_index >= 0 &&
                prospero_secondary_subtitle_stream_index < static_cast<int>(play_fmt->nb_streams)) {
                AVStream* s2 = play_fmt->streams[prospero_secondary_subtitle_stream_index];
                const AVDictionaryEntry* l2 =
                    s2 ? av_dict_get(s2->metadata, "language", nullptr, 0) : nullptr;
                second = (l2 && l2->value && l2->value[0]) ? l2->value : "2nd";
            }
            const size_t used = std::strlen(subTrackBuf);
            std::snprintf(subTrackBuf + used, sizeof(subTrackBuf) - used,
                          used ? " + %s" : "+ %s", second);
        }
        fmtRead.release();
        play_fmt = nullptr;

        // A stream with several video qualities (an HLS master): show the one
        // playing beside the audio, so R2 (Quality & Audio) is discoverable.
        {
            const auto variants = playback->getVideoVariants();
            if (variants.size() > 1) {
                const int activeVideo = playback->getActiveVideoStream();
                for (const auto& v : variants) {
                    if (v.streamIndex != activeVideo) continue;
                    const size_t used = std::strlen(audioTrackBuf);
                    std::snprintf(audioTrackBuf + used, sizeof(audioTrackBuf) - used,
                                  used ? "  -  %dp%s" : "%dp%s", v.height,
                                  playback->isVideoQualityPinned() ? "" : " AUTO");
                    break;
                }
            }
        }

        // #151: a non-zero Settings > Audio > AUDIO DELAY shows beside the
        // track, so a viewer whose sound is offset can see why.
        if (const int delayMs = evo_av_get_audio_delay_ms()) {
            const size_t used = std::strlen(audioTrackBuf);
            std::snprintf(audioTrackBuf + used, sizeof(audioTrackBuf) - used,
                          used ? "  -  Delay %+d ms" : "Delay %+d ms", delayMs);
        }

        p.audio_track = audioTrackBuf[0] ? audioTrackBuf : "";
        p.sub_track   = subTrackBuf[0]   ? subTrackBuf   : "";
        p.sub_delay_ms = prospero_subtitle_enabled ? prospero_subtitle_delay_ms : 0;
        p.is_live = playback->isLiveSource() ? 1 : 0;
        p.audio_badge = chLabel[0] ? chLabel : ((evo_audio_channels == 8) ? "7.1" : "STEREO");
        p.decoder_badge = (evo_pb_active_backend() == EVO_VDEC_BACKEND_NATIVE) ? "Hardware" : "Software";
        /* #103: what the upscaler did to the last frame, so it is visible on the
         * OSD rather than only in Media Info. Plain "Off" = switched off in
         * Settings -> no badge. */
        if (!playback->isMusicMode()) {
            static const struct { const char* label; const char* badge; int active; } k_up[] = {
                { "Sharp",                  "SHARP UPSCALE",        1 },
                { "AI (Standard)",          "AI UPSCALE",           1 },
                { "AI (Large)",             "AI UPSCALE · LARGE",   1 },
                { "AI (Maximum)",           "AI UPSCALE · MAX",     1 },
                { "Off (source >= output)", "UPSCALE OFF · NATIVE", 0 },
                { "Off (unavailable)",      "UPSCALE OFF",          0 },
            };
            const char* up = evo_agc_upscale_label();
            for (const auto& e : k_up) {
                if (std::strcmp(up, e.label) == 0) {
                    p.upscale_badge = e.badge;
                    p.upscale_active = e.active;
                    break;
                }
            }

            /* #105: what motion smoothing did to the last frame */
            static const struct { const char* label; const char* badge; int active; } k_sm[] = {
                { "Low",                    "SMOOTHING · LOW",      1 },
                { "High",                   "SMOOTHING · HIGH",     1 },
                { "Off (>= 50 fps)",        "SMOOTH OFF · HIGH FPS", 0 },
                { "Off (10-bit/HDR)",       "SMOOTH OFF · 10-BIT",  0 },
                { "Off (source > 1080p)",   "SMOOTH OFF · 4K",      0 },
                { "Off (unavailable)",      "SMOOTH OFF",           0 },
                { "Off (scratch alloc failed)", "SMOOTH OFF",       0 },
                { "Off (GPU over budget)",  "SMOOTH OFF · CAPPED",  0 },
            };
            const char* sm = evo_agc_motion_smoothing_label();
            for (const auto& e : k_sm) {
                if (std::strcmp(sm, e.label) == 0) {
                    p.smooth_badge = e.badge;
                    p.smooth_active = e.active;
                    break;
                }
            }
        }
        p.deepblack_badge = evo_agc_deepblack_badge();   /* #119 */
        p.position_sec = playback->getPositionSeconds();
        p.duration_sec = playback->getDurationSeconds();
        p.percentage = playback->getPercentage();
        p.paused = playback->isPaused() ? 1 : 0;
        p.scrub_active = playback->isScrubbing() ? 1 : 0;
        p.loading = (!playback->isMusicMode() &&
                     (!video_frame_loaded || g_pp_pb.seek_discarding)) ? 1 : 0;
        p.scrub_target = playback->getScrubTargetSeconds();
        /* Scrub preview: ask the worker for the frame under the cursor and hand
         * on whatever it has published since this scrub began (the baseline
         * keeps the last scrub's frame from flashing up first). */
        {
            static std::vector<uint32_t> thumbPixels;
            static unsigned long long thumbBaseline = 0, thumbSerial = 0;
            /* current_media_path is empty for a provider stream; its URL is the file path. */
            const char *thumbPath = current_media_path[0] ? current_media_path : playback->getCurrentFilePath().c_str();
            if (p.scrub_active && thumbPath[0] && !playback->isMusicMode()) {
                if (!m_scrubThumbActive) {
                    m_scrubThumbActive = true;
                    thumbBaseline = prospero_thumbnail_serial();
                    thumbSerial = 0;
                }
                std::string credThumb = NetworkStorageService::attachCredentials(thumbPath ? thumbPath : "");
                prospero_thumbnail_request(credThumb.c_str(), p.scrub_target, 1);
                const int words = PROSPERO_THUMB_W * PROSPERO_THUMB_H;
                if (static_cast<int>(thumbPixels.size()) < words)
                    thumbPixels.resize(static_cast<size_t>(words));
                const unsigned long long now = prospero_thumbnail_serial();
                if (now && now != thumbSerial && now != thumbBaseline) {
                    const unsigned long long got = prospero_thumbnail_snapshot(thumbPixels.data(), words);
                    if (got) {
                        if (!thumbSerial)
                            evo_boot_log("thumb: first preview frame of this scrub at %.0fs", p.scrub_target);
                        thumbSerial = got;
                    }
                }
                if (thumbSerial) {
                    p.scrub_thumb = thumbPixels.data();
                    p.scrub_thumb_w = PROSPERO_THUMB_W;
                    p.scrub_thumb_h = PROSPERO_THUMB_H;
                    p.scrub_thumb_serial = thumbSerial;
                }
            } else {
                m_scrubThumbActive = false;
            }
        }
        p.view_mode = static_cast<int>(playback->getViewMode());
        p.show_stats = m_showStatsForNerds ? 1 : 0;
        p.alpha = m_osdVisibilityAlpha;
        p.subtitle_text = activeSubText[0] ? activeSubText : nullptr;
        if (hasSubImage) {
            p.subtitle_image = subImage.pixels;
            p.subtitle_image_x = subImage.x;
            p.subtitle_image_y = subImage.y;
            p.subtitle_image_w = subImage.w;
            p.subtitle_image_h = subImage.h;
            p.subtitle_image_canvas_w = subImage.canvas_w;
            p.subtitle_image_canvas_h = subImage.canvas_h;
        }
        p.subtitle_face = prospero_subtitle_face;
        p.subtitle_raised = 1;
        p.subtitle_text2 = secondarySubText[0] ? secondarySubText : nullptr;
        p.subtitle2_position = prospero_secondary_position;
        p.subtitle2_color = prospero_secondary_color;
        p.subtitle2_face = prospero_secondary_face;
        p.subtitle2_background = prospero_secondary_background;
        p.subtitle_style = prospero_subtitle_style;
        p.subtitle_color = prospero_subtitle_color;            /* #231 */
        p.subtitle_lift = prospero_subtitle_lift;
        p.subtitle_background = prospero_subtitle_background;
        p.chrome_hidden = 0;
        p.skip_label = g_skip.shown >= 0 ? g_skip.label.c_str() : nullptr;   /* #219 */
        p.fps = perf_render_fps;
        p.debug_overlay = evo_fps_counter_enabled();
        p.music_mode = playback->isMusicMode() ? 1 : 0;
        p.music_codec = "AUDIO";
        p.music_cover = playback->musicCover(&p.music_cover_w, &p.music_cover_h,
                                             &p.music_cover_gen);

        /* #150: chapters. */
        static double chapterStarts[128];
        static char chapterTitle[96], scrubChapterTitle[96];
        chapterTitle[0] = scrubChapterTitle[0] = '\0';
        if (metaService && !playback->isLiveSource() && !playback->isMusicMode()) {
            const int cn = static_cast<int>(std::min<size_t>(metaService->getChapterCount(), 128));
            for (int i = 0; i < cn; ++i)
                chapterStarts[i] = metaService->getChapter(i)->startTimeSeconds;
            p.chapter_count = cn;
            p.chapter_starts = chapterStarts;
            if (cn > 0) {
                int ci = metaService->getChapterIndexAtPosition(playback->getPositionSeconds());
                if (ci >= 0)
                    std::snprintf(chapterTitle, sizeof(chapterTitle), "%s", metaService->getChapter(ci)->title.c_str());
                if (playback->isScrubbing()) {
                    int si = metaService->getChapterIndexAtPosition(playback->getScrubTargetSeconds());
                    if (si >= 0)
                        std::snprintf(scrubChapterTitle, sizeof(scrubChapterTitle), "%s",
                                      metaService->getChapter(si)->title.c_str());
                }
                p.chapter_title = chapterTitle;
                p.scrub_chapter_title = scrubChapterTitle;
            }
        }

        /* #151: time left, and the clock time the video ends at. The end time
         * moves while paused, as the remaining time is fixed then. */
        static char remainingBuf[24], endsAtBuf[16];
        remainingBuf[0] = endsAtBuf[0] = '\0';
        if (!playback->isLiveSource() && !playback->isMusicMode() && p.duration_sec > 1.0) {
            const long left = static_cast<long>(std::max(0.0, p.duration_sec - p.position_sec));
            if (left >= 3600)
                std::snprintf(remainingBuf, sizeof(remainingBuf), "-%ld:%02ld:%02ld", left / 3600, (left / 60) % 60, left % 60);
            else
                std::snprintf(remainingBuf, sizeof(remainingBuf), "-%ld:%02ld", left / 60, left % 60);
            time_t endT = time(nullptr) + left;
            struct tm tmv;
            if (localtime_r(&endT, &tmv))
                std::snprintf(endsAtBuf, sizeof(endsAtBuf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
            p.remaining = remainingBuf;
            p.ends_at = endsAtBuf;
        }

        evo_rmlui_update_playback_params(&p);
        if (m_showStatsForNerds) {
            feedPerformanceHud();
        }
        evo_rmlui_render_playback_osd(framebuffer, width, height);
    } else if ((activeSubText[0] || secondarySubText[0] || hasSubImage || g_skip.shown >= 0) && !playback->isMusicMode() &&
               evo_rmlui_is_initialized()) {
        evo_playback_osd_params_t p;
        std::memset(&p, 0, sizeof(p));
        p.title = "Video Playback";
        p.subtitle_text = activeSubText;
        if (hasSubImage) {
            p.subtitle_image = subImage.pixels;
            p.subtitle_image_x = subImage.x;
            p.subtitle_image_y = subImage.y;
            p.subtitle_image_w = subImage.w;
            p.subtitle_image_h = subImage.h;
            p.subtitle_image_canvas_w = subImage.canvas_w;
            p.subtitle_image_canvas_h = subImage.canvas_h;
        }
        p.subtitle_face = prospero_subtitle_face;
        p.subtitle_raised = 0;
        p.subtitle_text2 = secondarySubText[0] ? secondarySubText : nullptr;
        p.subtitle2_position = prospero_secondary_position;
        p.subtitle2_color = prospero_secondary_color;
        p.subtitle2_face = prospero_secondary_face;
        p.subtitle2_background = prospero_secondary_background;
        p.subtitle_style = prospero_subtitle_style;
        p.subtitle_color = prospero_subtitle_color;            /* #231 */
        p.subtitle_lift = prospero_subtitle_lift;
        p.subtitle_background = prospero_subtitle_background;
        p.chrome_hidden = 1;
        p.skip_label = g_skip.shown >= 0 ? g_skip.label.c_str() : nullptr;   /* #219 */
        p.alpha = 255;
        p.fps = perf_render_fps;
        p.debug_overlay = evo_fps_counter_enabled();

        evo_rmlui_update_playback_params(&p);
        evo_rmlui_render_playback_osd(framebuffer, width, height);
    }
}

} // namespace evo
