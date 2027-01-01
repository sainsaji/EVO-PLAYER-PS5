/*
 * tests/test_cov_netstore.cpp - network storage over a fake FTP server.
 *
 * A small FTP server runs on 127.0.0.1 in a thread (greeting, USER/PASS, TYPE,
 * PASV, LIST, RETR, STOR, DELE, QUIT) so FtpClient and
 * NetworkStorageService::listEntries / testConnection run their real code:
 * the listing parsers (Unix, symlink, MLSD, DOS), sidecar cover art (#230),
 * transfers, and the error text a user reads. SMB has no library on the host
 * (SmbClient answers "SMB2 not supported"), which is used to check how those
 * failures are reported. Nothing leaves the machine.
 */

#include "evo/services/FileTransferService.hpp"
#include "evo/services/FtpClient.hpp"
#include "evo/services/NetArtFetcher.hpp"
#include "evo/services/NetworkStorageService.hpp"
#include "evo/services/SmbClient.hpp"
#include "evo_data_path.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
    extern int g_tests_run;
    extern int g_tests_passed;
    extern int g_tests_failed;
}

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

using namespace evo;

/* ---- the fake FTP server ---------------------------------------------- */

namespace {

struct FtpFake {
    int lfd = -1;
    int port = 0;
    std::atomic<bool> running{false};
    std::thread th;
    std::mutex mu;
    std::map<std::string, std::string> dirs;    /* LIST path -> listing text */
    std::map<std::string, std::string> files;   /* RETR / STOR / DELE */
    std::string greeting = "220 fake ftp ready";
    std::string pasvReply;                       /* "" = a real 227 */
    std::string lastDele;
    std::string lastPass;
    std::atomic<bool> holdGreeting{false};       /* a slow server: connected, no 220 yet */
    int sessions = 0;
};

FtpFake g_ftp;

int listenLocal(int *portOut, int fixedPort = 0)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(fixedPort));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0 || listen(fd, 4) != 0 ||
        getsockname(fd, reinterpret_cast<sockaddr *>(&a), &al) != 0) {
        close(fd);
        return -1;
    }
    *portOut = ntohs(a.sin_port);
    return fd;
}

int acceptWithin(int fd, int ms)
{
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, ms) != 1) return -1;
    return accept(fd, nullptr, nullptr);
}

void sendLine(int fd, const std::string &s)
{
    std::string l = s + "\r\n";
    (void)send(fd, l.data(), l.size(), MSG_NOSIGNAL);
}

bool readLine(int fd, std::string &buf, std::string &line)
{
    for (;;) {
        size_t nl = buf.find('\n');
        if (nl != std::string::npos) {
            line = buf.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            buf.erase(0, nl + 1);
            return true;
        }
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 3000) != 1) return false;
        char tmp[512];
        ssize_t n = recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<size_t>(n));
    }
}

void session(int c)
{
    std::string buf, line, user;
    int dl = -1;
    while (g_ftp.holdGreeting) usleep(1000);
    sendLine(c, g_ftp.greeting);
    if (g_ftp.greeting.compare(0, 3, "220") != 0) return;
    while (readLine(c, buf, line)) {
        const size_t sp = line.find(' ');
        const std::string cmd = line.substr(0, sp);
        const std::string arg = sp == std::string::npos ? "" : line.substr(sp + 1);
        if (cmd == "USER") {
            user = arg;
            sendLine(c, (user == "anon" || user == "anonymous") ? "230 anonymous in" : "331 password please");
        } else if (cmd == "PASS") {
            { std::lock_guard<std::mutex> lk(g_ftp.mu); g_ftp.lastPass = arg; }
            sendLine(c, arg == "good" ? "230 logged in" : "530 login incorrect");
        } else if (cmd == "TYPE") {
            sendLine(c, "200 type set");
        } else if (cmd == "PASV") {
            if (dl >= 0) close(dl);
            int dp = 0;
            dl = listenLocal(&dp);
            if (!g_ftp.pasvReply.empty()) {
                sendLine(c, g_ftp.pasvReply);
            } else {
                char r[96];
                std::snprintf(r, sizeof r, "227 Entering Passive Mode (127,0,0,1,%d,%d)", dp >> 8, dp & 255);
                sendLine(c, r);
            }
        } else if (cmd == "LIST" || cmd == "RETR" || cmd == "STOR") {
            std::string body;
            bool have;
            {
                std::lock_guard<std::mutex> lk(g_ftp.mu);
                if (cmd == "LIST") { have = g_ftp.dirs.count(arg) != 0; if (have) body = g_ftp.dirs[arg]; }
                else if (cmd == "RETR") { have = g_ftp.files.count(arg) != 0; if (have) body = g_ftp.files[arg]; }
                else have = arg.compare(0, 4, "/up/") == 0 || arg.compare(0, 13, "/tmp/evo_cov_") == 0;
            }
            if (!have || dl < 0) {
                sendLine(c, "550 no such file or directory");
                if (dl >= 0) { close(dl); dl = -1; }
                continue;
            }
            sendLine(c, "150 opening data connection");
            int d = acceptWithin(dl, 3000);
            close(dl);
            dl = -1;
            if (d < 0) { sendLine(c, "425 no data connection"); continue; }
            if (cmd == "STOR") {
                std::string got;
                char tmp[4096];
                ssize_t n;
                while ((n = recv(d, tmp, sizeof tmp, 0)) > 0) got.append(tmp, static_cast<size_t>(n));
                std::lock_guard<std::mutex> lk(g_ftp.mu);
                g_ftp.files[arg] = got;
            } else {
                (void)send(d, body.data(), body.size(), MSG_NOSIGNAL);
            }
            close(d);
            sendLine(c, "226 transfer complete");
        } else if (cmd == "DELE") {
            std::lock_guard<std::mutex> lk(g_ftp.mu);
            g_ftp.lastDele = arg;
            sendLine(c, g_ftp.files.erase(arg) ? "250 deleted" : "550 not found");
        } else if (cmd == "QUIT") {
            sendLine(c, "221 bye");
            break;
        } else {
            sendLine(c, "502 not implemented");
        }
    }
    if (dl >= 0) close(dl);
}

void serverLoop()
{
    while (g_ftp.running) {
        int c = acceptWithin(g_ftp.lfd, 100);
        if (c < 0) continue;
        g_ftp.sessions++;
        session(c);
        close(c);
    }
}

bool ftpStart(int fixedPort = 0)
{
    g_ftp.lfd = listenLocal(&g_ftp.port, fixedPort);
    if (g_ftp.lfd < 0) return false;
    g_ftp.running = true;
    g_ftp.th = std::thread(serverLoop);
    return true;
}

void ftpStop()
{
    g_ftp.running = false;
    if (g_ftp.th.joinable()) g_ftp.th.join();
    if (g_ftp.lfd >= 0) close(g_ftp.lfd);
    g_ftp.lfd = -1;
}

const char *kListing =
    "total 9\r\n"
    "drwxr-xr-x 1 user group 0 Jan 1 12:00 Season 1\r\n"
    "-rw-r--r-- 1 user group 1000 Jan 1 12:00 Movie (2020).mkv\r\n"
    "-rw-r--r-- 1 user group 200 Jan 1 12:00 Movie (2020).jpg\r\n"
    "-rw-r--r-- 1 user group 300 Jan 1 2020 poster.jpg\r\n"
    "-rw-r--r-- 1 user 4096 Feb 2 10:00 short form.mp3\r\n"
    "lrwxrwxrwx 1 user group 9 Jan 1 12:00 usb -> /mnt/usb0\r\n"
    "drwxr-xr-x 1 user group 0 Jan 1 12:00 .\r\n"
    "drwxr-xr-x 1 user group 0 Jan 1 12:00 $RECYCLE.BIN\r\n"
    "type=file;size=55;modify=20260101000000; notes.srt\r\n"
    "type=dir;modify=20260101000000; Extras\r\n"
    "01-01-20  12:00PM       <DIR>          Old Dir\r\n"
    "01-01-20  12:00PM             12345678 Clip.mp4\r\n"
    "\r\n";

const FtpFileEntry *findEntry(const std::vector<FtpFileEntry> &v, const char *name)
{
    for (const auto &e : v)
        if (e.name == name) return &e;
    return nullptr;
}

const BrowserEntry *findBrowser(const std::vector<BrowserEntry> &v, const char *name)
{
    for (const auto &e : v)
        if (e.name == name) return &e;
    return nullptr;
}

int s_progressCalls;
uint64_t s_progressTotal;
bool progressAll(void *, uint64_t total, uint32_t) { s_progressCalls++; s_progressTotal = total; return true; }
bool progressCancel(void *, uint64_t, uint32_t) { return false; }

}  // namespace

static void ns_ftp_client(void)
{
    TEST_START("FTP: sign-in, listings, transfers, errors");
    FtpClient f;
    std::vector<FtpFileEntry> list;
    std::vector<uint8_t> data;

    TEST_ASSERT(!f.list("/media", list) && f.getLastError() == "Not connected", "list before connect");
    TEST_ASSERT(!f.retrieveFile("/x", 10, data) && f.getLastError() == "Not connected", "retr before connect");
    TEST_ASSERT(!f.storeFile("/up/x", "/tmp/none") && f.getLastError() == "Not connected", "stor before connect");
    TEST_ASSERT(!f.removeFile("/x") && f.getLastError() == "Not connected", "dele before connect");

    TEST_ASSERT(!f.connectServer("127.0.0.1", 1, "u", "good", 2) &&
                f.getLastError() == "Failed to connect to 127.0.0.1:1", "dead port");
    TEST_ASSERT(!f.connectServer("127.0.0.1", g_ftp.port, "u", "bad", 2) &&
                f.getLastError() == "Authentication failed (code 530)" && !f.isConnected(), "wrong password");
    g_ftp.greeting = "421 too many users";
    TEST_ASSERT(!f.connectServer("127.0.0.1", g_ftp.port, "u", "good", 2) &&
                f.getLastError() == "Welcome greeting failed (code 421)", "busy server");
    g_ftp.greeting = "220-multi line\r\n220 fake ftp ready";
    TEST_ASSERT(f.connectServer("127.0.0.1", g_ftp.port, "anon", "", 2) && f.isConnected(), "anonymous, multi-line greeting");
    g_ftp.greeting = "220 fake ftp ready";
    TEST_ASSERT(f.connectServer("127.0.0.1", g_ftp.port, "u", "good", 2) && f.isConnected(), "signed in");

    TEST_ASSERT(f.list("/media", list), "listed");
    TEST_ASSERT(list.size() == 10, "ten entries (., $RECYCLE.BIN, total, blank dropped)");
    const FtpFileEntry *e = findEntry(list, "Movie (2020).mkv");
    TEST_ASSERT(e && !e->isDirectory && e->size == 1000, "unix file, spaces in name");
    TEST_ASSERT((e = findEntry(list, "Season 1")) && e->isDirectory, "unix dir");
    /* BUG #322: no group column + a space in the name is read as the full layout:
     * size from the month column, name cut at the space. Should be "short form.mp3", 4096. */
    TEST_ASSERT(!findEntry(list, "short form.mp3") && (e = findEntry(list, "form.mp3")) && e->size == 0,
                "BUG #322: no-group line with a spaced name is misread");
    TEST_ASSERT((e = findEntry(list, "usb")) && e->isDirectory, "symlink: target stripped, browsed as a folder");
    TEST_ASSERT((e = findEntry(list, "notes.srt")) && e->size == 55 && !e->isDirectory, "MLSD file");
    TEST_ASSERT((e = findEntry(list, "Extras")) && e->isDirectory && e->size == 0, "MLSD dir");
    TEST_ASSERT((e = findEntry(list, "Old Dir")) && e->isDirectory, "DOS dir");
    TEST_ASSERT((e = findEntry(list, "Clip.mp4")) && e->size == 12345678 && !e->isDirectory, "DOS file");
    TEST_ASSERT(!f.list("/nope", list) && f.getLastError() == "LIST failed (code 550)" && list.empty(), "missing folder");

    TEST_ASSERT(f.retrieveFile("/media/poster.jpg", 1 << 20, data) && std::string(data.begin(), data.end()) == "JPEGDATA", "retr");
    TEST_ASSERT(!f.retrieveFile("/media/poster.jpg", 4, data) && f.getLastError() == "File exceeds maximum size" && data.empty(), "too big");
    TEST_ASSERT(!f.retrieveFile("/media/none.jpg", 100, data) && f.getLastError() == "RETR failed (code 550)", "no such file");

    const char *local = "/tmp/evo_cov_ftp_up.txt";
    FILE *lf = std::fopen(local, "wb");
    std::fputs("upload body", lf);
    std::fclose(lf);
    s_progressCalls = 0;
    TEST_ASSERT(f.storeFile("/up/a.txt", local, progressAll, nullptr, 5), "stored");
    {
        std::lock_guard<std::mutex> lk(g_ftp.mu);
        TEST_ASSERT(g_ftp.files["/up/a.txt"] == "upload body", "server got the bytes");
    }
    TEST_ASSERT(s_progressCalls == 1 && s_progressTotal == 11, "progress reported");
    TEST_ASSERT(!f.storeFile("/up/b.txt", local, progressCancel, nullptr, 5) && f.getLastError() == "Cancelled", "cancelled");
    TEST_ASSERT(g_ftp.lastDele == "/up/b.txt", "partial upload deleted");
    TEST_ASSERT(!f.storeFile("/ro/c.txt", local) && f.getLastError() == "STOR rejected (code 550)", "refused");
    TEST_ASSERT(!f.storeFile("/up/d.txt", "/tmp/evo_cov_no_such_file") &&
                f.getLastError().compare(0, 18, "Cannot open source") == 0, "no local file");
    std::remove(local);

    TEST_ASSERT(f.removeFile("/up/a.txt"), "deleted");
    TEST_ASSERT(!f.removeFile("/up/a.txt") && f.getLastError() == "DELE failed (code 550)", "already gone");

    g_ftp.pasvReply = "502 no passive";
    TEST_ASSERT(!f.list("/media", list) && f.getLastError() == "PASV rejected (code 502)", "PASV refused");
    g_ftp.pasvReply = "227 no numbers here";
    TEST_ASSERT(!f.list("/media", list) && f.getLastError() == "Malformed PASV response", "PASV malformed");
    g_ftp.pasvReply = "227 Entering Passive Mode (a,b)";
    TEST_ASSERT(!f.list("/media", list) && f.getLastError() == "Failed to parse PASV port", "PASV numbers");
    g_ftp.pasvReply = "227 Entering Passive Mode (127,0,0,1,0,1)";
    TEST_ASSERT(!f.list("/media", list) && f.getLastError() == "Failed to open data socket to 127.0.0.1:1", "PASV dead port");
    g_ftp.pasvReply.clear();
    f.disconnect();
    TEST_ASSERT(!f.isConnected(), "disconnected");
    TEST_PASS();
}

static void ns_list_entries(void)
{
    TEST_START("Network storage: FTP listing with cover art");
    auto &svc = NetworkStorageService::getInstance();
    NetworkShare s;
    s.id = "cov_ftp";
    s.name = "Cov FTP";
    s.protocol = NetworkProtocol::FTP;
    s.host = "127.0.0.1";
    s.port = g_ftp.port;
    s.user = "u";
    s.password = "good";
    s.startPath = "/media";
    s.art = true;
    svc.addShare(s);

    std::vector<BrowserEntry> out;
    std::string err;
    TEST_ASSERT(svc.listEntries("cov_ftp", "", out, err) && err.empty() && out.size() == 10, "start folder listed");
    const BrowserEntry *m = findBrowser(out, "Movie (2020).mkv");
    TEST_ASSERT(m && m->category == FileCategory::Video && m->directoryType == 8, "video file");
    TEST_ASSERT(m->artPath == "/media/Movie (2020).jpg", "same-name sidecar picked");
    char key[160];
    std::snprintf(key, sizeof key, "ftp://127.0.0.1:%d/media/Movie (2020).jpg|200|0", g_ftp.port);
    TEST_ASSERT(m->artKey == key, "art cache key: server, path, size, time");
    TEST_ASSERT(m->fullPath.find("/media/Movie") != std::string::npos && m->fullPath.compare(0, 6, "ftp://") == 0, "media url");
    const BrowserEntry *c = findBrowser(out, "Clip.mp4");
    TEST_ASSERT(c && c->artPath == "/media/poster.jpg", "folder poster for the rest");
    const BrowserEntry *d = findBrowser(out, "Season 1");
    TEST_ASSERT(d && d->category == FileCategory::Folder && d->directoryType == 4 && d->artPath.empty(), "folders get no art");
    const BrowserEntry *img = findBrowser(out, "poster.jpg");
    TEST_ASSERT(img && img->category == FileCategory::Image && img->artPath.empty(), "images get no art");
    TEST_ASSERT(findBrowser(out, "notes.srt")->category == FileCategory::Document, "subtitle is a document");

    const int sessions = g_ftp.sessions;
    TEST_ASSERT(svc.listEntries("cov_ftp", "/media/", out, err) && out.size() == 10, "trailing slash");
    TEST_ASSERT(g_ftp.sessions == sessions, "connection reused");

    s.art = false;
    svc.addShare(s);                               /* same id: replaced */
    TEST_ASSERT(svc.listEntries("cov_ftp", "/media", out, err) && findBrowser(out, "Movie (2020).mkv")->artPath.empty(), "art off");

    TEST_ASSERT(!svc.listEntries("cov_ftp", "/gone", out, err) && err == "LIST failed (code 550)" && out.empty(), "missing folder, after a retry");
    TEST_ASSERT(!svc.listEntries("no_such_share", "/", out, err) && err == "Network share not found", "unknown share");

    /* #323: an edit (same id) drops the open connection, so a share edited to a
     * dead port fails instead of listing the old server. */
    s.port = 1;
    svc.addShare(s);
    TEST_ASSERT(!svc.listEntries("cov_ftp", "/media", out, err) && out.empty(),
                "edited share uses its new settings");
    s.port = g_ftp.port;
    s.password = "bad";
    s.id = "cov_ftp_bad";
    svc.addShare(s);
    TEST_ASSERT(!svc.listEntries("cov_ftp_bad", "/media", out, err) && err == "Authentication failed (code 530)", "wrong password");

    NetworkShare smb;
    smb.id = "cov_smb";
    smb.protocol = NetworkProtocol::SMB;
    smb.host = "127.0.0.1";
    smb.port = g_ftp.port;
    smb.startPath = "/";
    svc.addShare(smb);
    TEST_ASSERT(!svc.listEntries("cov_smb", "", out, err) && err == "SMB2 not supported", "SMB server root (no libsmb2 here)");
    TEST_ASSERT(!svc.listEntries("cov_smb", "/Public/Films", out, err) && err == "SMB2 not supported on this platform", "SMB share");

    svc.removeShare("cov_ftp");
    svc.removeShare("cov_ftp_bad");
    svc.removeShare("cov_smb");
    TEST_ASSERT(!svc.getShare("cov_ftp") && !svc.getShare("cov_smb"), "removed");
    TEST_PASS();
}

/* A server is removed while its listing waits for the greeting: the login that
 * goes out must still be its own, not the next server's in the list. */
static void ns_remove_while_listing(void)
{
    TEST_START("Network storage: server removed during its listing");
    auto &svc = NetworkStorageService::getInstance();
    NetworkShare a;
    a.id = "cov_slow";
    a.host = "127.0.0.1";
    a.port = g_ftp.port;
    a.user = "u";
    a.password = "good";
    NetworkShare b = a;
    b.id = "cov_other";
    b.password = "other-secret";
    svc.addShare(a);
    svc.addShare(b);

    std::vector<BrowserEntry> out, out2;
    std::string err, err2;
    bool ok = false;
    const int sessions = g_ftp.sessions;
    g_ftp.holdGreeting = true;
    std::thread worker([&] { ok = svc.listEntries("cov_slow", "/media", out, err); });
    for (int i = 0; i < 200 && g_ftp.sessions == sessions; i++) usleep(10 * 1000);
    usleep(50 * 1000);
    svc.removeShare("cov_slow");
    /* Up Next asking now must not share the connection being set up. */
    const bool second = svc.listEntries("cov_other", "/media", out2, err2);
    g_ftp.holdGreeting = false;
    worker.join();
    svc.removeShare("cov_other");
    {
        std::lock_guard<std::mutex> lk(g_ftp.mu);
        TEST_ASSERT(g_ftp.lastPass == "good", "another server's password was sent");
    }
    TEST_ASSERT(ok && out.size() == 10, "the running listing finished");
    TEST_ASSERT(!second && err2 == "Another folder is still loading", "second listing refused");
    TEST_PASS();
}

static void ns_test_connection(void)
{
    TEST_START("Network storage: connection test stages");
    NetworkShare s;
    s.protocol = NetworkProtocol::FTP;
    s.host = "127.0.0.1";
    s.port = g_ftp.port;
    s.user = "u";
    s.password = "good";
    s.startPath = "/media";
    NetworkTestResult r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Ok && r.message.empty(), "ftp ok");
    s.startPath = "/nope";
    r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Folder && r.message == "Start folder /nope not found.", "missing start folder");
    s.startPath = "";
    s.password = "bad";
    r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Login && r.message == "Login refused. Check user and password.", "ftp login");
    s.port = 1;
    r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Address && r.message == "Can't reach 127.0.0.1. Check the address.", "unreachable");

    s.protocol = NetworkProtocol::SMB;
    s.port = g_ftp.port;                           /* reachable; no SMB library behind it */
    s.startPath = "/";
    r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Login && r.shares.empty(), "smb share list refused");
    s.startPath = "/Public";
    r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Share && r.message == "Share Public not found on 127.0.0.1.", "smb share");
    s.protocol = static_cast<NetworkProtocol>(7);
    r = NetworkStorageService::testConnection(s);
    TEST_ASSERT(r.stage == NetworkTestStage::Address && r.message == "Unknown protocol", "unknown protocol");
    TEST_PASS();
}

static void ns_probe_status(void)
{
    TEST_START("Network storage: reachability probe and server status");
    TEST_ASSERT(NetworkStorageService::probeReachable("127.0.0.1", g_ftp.port, 1000, true) >= 1, "ftp greeting");
    TEST_ASSERT(NetworkStorageService::probeReachable("127.0.0.1", g_ftp.port, 1000, false) >= 1, "port open");
    g_ftp.greeting = "421 busy";
    TEST_ASSERT(NetworkStorageService::probeReachable("127.0.0.1", g_ftp.port, 1000, true) == -1, "not a 220");
    g_ftp.greeting = "220 fake ftp ready";
    TEST_ASSERT(NetworkStorageService::probeReachable("127.0.0.1", 1, 500) == -1, "closed port");
    TEST_ASSERT(NetworkStorageService::probeReachable("", 21, 500) == -1, "no host");

    std::string host;
    int port = 0;
    bool ftp = false;
    TEST_ASSERT(NetworkStorageService::parseServerUrl("smb://nas/Films/a.mkv", host, port, ftp) && host == "nas" && port == 445 && !ftp, "smb");
    TEST_ASSERT(NetworkStorageService::parseServerUrl("ftp://me:pw@box:2121/x", host, port, ftp) && host == "box" && port == 2121 && ftp, "ftp with user and port");
    TEST_ASSERT(NetworkStorageService::parseServerUrl("ftp://box", host, port, ftp) && port == 21, "ftp default port");
    TEST_ASSERT(!NetworkStorageService::parseServerUrl("http://box/", host, port, ftp) &&
                !NetworkStorageService::parseServerUrl("ftp:///x", host, port, ftp) &&
                !NetworkStorageService::parseServerUrl("smb://box:0/", host, port, ftp), "refused");
    TEST_ASSERT(NetworkStorageService::serverStatusForUrl("http://x/") == -1, "not a server url");

    /* First ask starts a probe and says "not known"; the answer is cached. */
    char url[96];
    std::snprintf(url, sizeof url, "ftp://u@127.0.0.1:%d/media/a.mkv", g_ftp.port);
    TEST_ASSERT(NetworkStorageService::serverStatusForUrl(url) == -1, "not known yet");
    int st = -1;
    for (int t = 0; t < 300 && st < 0; t++) { usleep(10 * 1000); st = NetworkStorageService::serverStatusForUrl(url); }
    TEST_ASSERT(st == 1, "online");
    TEST_ASSERT(NetworkStorageService::serverStatusForUrl(url) == 1, "cached");
    TEST_ASSERT(NetworkStorageService::serverStatusForUrl("smb://127.0.0.1:1/Films") == -1, "smb not known yet");
    st = -1;
    for (int t = 0; t < 400 && st < 0; t++) { usleep(10 * 1000); st = NetworkStorageService::serverStatusForUrl("smb://127.0.0.1:1/Films"); }
    TEST_ASSERT(st == 0, "offline");
    TEST_PASS();
}

static void ns_smb_client(void)
{
    TEST_START("SMB client: host build has no SMB library");
    SmbClient c;
    std::vector<std::string> shares;
    std::vector<SmbFileEntry> entries;
    std::vector<uint8_t> data;
    TEST_ASSERT(!c.connectShare("127.0.0.1", 445, "u", "p", "", "Public", 1) &&
                c.getLastError() == "SMB2 not supported on this platform", "connect");
    TEST_ASSERT(!c.list("/x", entries) && entries.empty() && c.getLastError() == "SMB2 not supported", "list");
    TEST_ASSERT(!c.readFile("/x", 10, data) && c.getLastError() == "SMB2 not supported", "read");
    TEST_ASSERT(!c.listShares("127.0.0.1", 445, "u", "p", "", shares, 1) && shares.empty(), "shares");
    c.disconnect();
    TEST_PASS();
}

static void ns_art_fetcher(void)
{
    TEST_START("Cover art fetcher: own FTP connection, SMB refusal");
    NetArtFetcher f;
    NetArtRequest r;
    std::vector<uint8_t> out;
    r.share.protocol = NetworkProtocol::FTP;
    r.share.host = "127.0.0.1";
    r.share.port = g_ftp.port;
    r.share.user = "u";
    r.share.password = "good";
    r.path = "/media/poster.jpg";
    const int s0 = g_ftp.sessions;
    TEST_ASSERT(f.fetch(r, out) && std::string(out.begin(), out.end()) == "JPEGDATA", "fetched");
    TEST_ASSERT(f.fetch(r, out) && g_ftp.sessions == s0 + 1, "second fetch reuses the connection");
    r.path = "/media/none.jpg";
    TEST_ASSERT(!f.fetch(r, out) && out.empty(), "missing image");
    r.path = "/media/poster.jpg";
    TEST_ASSERT(f.fetch(r, out) && g_ftp.sessions == s0 + 2, "a failure drops the connection: a new one");
    r.share.user = "anon";
    TEST_ASSERT(f.fetch(r, out) && g_ftp.sessions == s0 + 3, "another account: another connection");
    r.share.password = "bad";
    r.share.user = "u";
    TEST_ASSERT(!f.fetch(r, out), "login refused");

    r.share.protocol = NetworkProtocol::SMB;
    r.path = "";
    TEST_ASSERT(!f.fetch(r, out), "SMB: no share in the path");
    r.path = "/Public/poster.jpg";
    TEST_ASSERT(!f.fetch(r, out) && out.empty(), "SMB: no library on the host");
    f.disconnect();
    TEST_PASS();
}

/* Big copies are handed to the console's FTP daemon on 127.0.0.1:2121. The
 * fake server stands in for it; a 64 MiB sparse file crosses the threshold. */
static void ns_loopback_copy(void)
{
    TEST_START("File ops: big copy through the loopback FTP daemon");
    ftpStop();
    if (!ftpStart(2121)) {
        ftpStart();
        TEST_PASS();                                /* 2121 is taken on this host: nothing to test */
        return;
    }
    const char *dir = "/tmp/evo_cov_ftscopy";
    std::string cmd = std::string("rm -rf ") + dir + " /tmp/evo_ftp_refused && mkdir -p " + dir + "/dst /tmp/evo_ftp_refused";
    if (std::system(cmd.c_str()) != 0) { /* best effort */ }
    const std::string big = std::string(dir) + "/big.bin";
    int fd = open(big.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    const off_t size = 64 * 1024 * 1024;
    if (fd >= 0) { if (ftruncate(fd, size) != 0) { /* ignore */ } close(fd); }

    FileTransferService t;
    const std::string dst = std::string(dir) + "/dst";
    TEST_ASSERT(t.startCopy(big, dst), "started");
    for (int i = 0; i < 1000 && t.isBusy(); i++) usleep(10 * 1000);
    TransferProgress p = t.getProgress();
    TEST_ASSERT(p.status == TransferStatus::Completed && p.bytesTransferred == (uint64_t)size, "completed");
    {
        std::lock_guard<std::mutex> lk(g_ftp.mu);
        auto it = g_ftp.files.find(dst + "/big.bin");
        TEST_ASSERT(it != g_ftp.files.end() && it->second.size() == (size_t)size, "the daemon wrote it, not EVO");
        g_ftp.files.erase(it);
    }
    struct stat st;
    TEST_ASSERT(stat((dst + "/big.bin").c_str(), &st) != 0, "nothing written in-process");

    /* The daemon refuses the path: EVO copies it itself. */
    TEST_ASSERT(t.startCopy(big, "/tmp/evo_ftp_refused"), "started");
    for (int i = 0; i < 1000 && t.isBusy(); i++) usleep(10 * 1000);
    p = t.getProgress();
    TEST_ASSERT(p.status == TransferStatus::Completed && p.bytesTransferred == (uint64_t)size, "completed in-process");
    TEST_ASSERT(stat("/tmp/evo_ftp_refused/big.bin", &st) == 0 && st.st_size == size, "written by EVO");

    cmd = std::string("rm -rf ") + dir + " /tmp/evo_ftp_refused";
    if (std::system(cmd.c_str()) != 0) { /* best effort */ }
    ftpStop();
    ftpStart();
    TEST_PASS();
}

extern "C" void test_cov_netstore(void)
{
    {
        std::lock_guard<std::mutex> lk(g_ftp.mu);
        g_ftp.dirs["/media"] = kListing;
        g_ftp.dirs["/media/"] = kListing;
        g_ftp.files["/media/poster.jpg"] = "JPEGDATA";
    }
    if (!ftpStart()) {
        TEST_START("Network storage: fake FTP server");
        TEST_FAIL("could not start the fake FTP server");
        return;
    }
    ns_ftp_client();
    ns_list_entries();
    ns_remove_while_listing();
    ns_test_connection();
    ns_probe_status();
    ns_smb_client();
    ns_art_fetcher();
    ns_loopback_copy();
    ftpStop();
}
