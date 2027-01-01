/*
 * tests/test_cov_files.cpp - the local file browser and file operations.
 *
 * FileSystemBrowser: file kinds, sorting, hidden entries, symlinks, search,
 * moving up and down folders, the source picker and the saved last folder.
 * FileTransferService: copy, move and delete on a worker thread, name
 * collisions, folders, cancel, paste from the clipboard, rename, new folder.
 *
 * Everything runs in /tmp/evo_cov_files. The console's own mounts (/mnt/usbN,
 * /data) do not exist here and are never created, so the drive-list branches
 * are only reached through paths that are absent.
 */

#include "evo/services/FileSystemBrowser.hpp"
#include "evo/services/FileTransferService.hpp"
#include "evo_data_path.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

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

#define FX "/tmp/evo_cov_files"

namespace {

void writeFile(const std::string &p, const std::string &text)
{
    FILE *f = std::fopen(p.c_str(), "wb");
    if (f) { std::fwrite(text.data(), 1, text.size(), f); std::fclose(f); }
}

std::string readFile(const std::string &p)
{
    FILE *f = std::fopen(p.c_str(), "rb");
    if (!f) return "<missing>";
    std::string s;
    char b[4096];
    size_t n;
    while ((n = std::fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    std::fclose(f);
    return s;
}

bool exists(const std::string &p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

void rmTree(const std::string &p)
{
    std::string cmd = "rm -rf '" + p + "'";
    if (std::system(cmd.c_str()) != 0) { /* best effort */ }
}

void mkdirs(const std::string &p)
{
    std::string cmd = "mkdir -p '" + p + "'";
    if (std::system(cmd.c_str()) != 0) { /* best effort */ }
}

bool waitDone(FileTransferService &t)
{
    for (int i = 0; i < 500 && t.isBusy(); i++) usleep(10 * 1000);
    return !t.isBusy();
}

const BrowserEntry *find(const FileSystemBrowser &b, const char *name)
{
    for (const auto &e : b.getEntries())
        if (e.name == name) return &e;
    return nullptr;
}

}  // namespace

static void fs_classify(void)
{
    TEST_START("File browser: file kinds and labels");
    FileSystemBrowser b;
    TEST_ASSERT(b.classifyFile("x", 4) == FileCategory::Folder, "folder");
    TEST_ASSERT(b.classifyFile("MOVIE.MKV", 8) == FileCategory::Video && b.classifyFile("a.obu", 8) == FileCategory::Video, "video");
    TEST_ASSERT(b.classifyFile("a.flac", 8) == FileCategory::Audio && b.classifyFile("a.qoa", 8) == FileCategory::Audio, "audio");
    TEST_ASSERT(b.classifyFile("a.webp", 8) == FileCategory::Image, "image");
    TEST_ASSERT(b.classifyFile("a.srt", 8) == FileCategory::Document && b.classifyFile("a.csv", 8) == FileCategory::Document, "document");
    TEST_ASSERT(b.classifyFile("a.iso", 8) == FileCategory::DiscImage, "disc");
    TEST_ASSERT(b.classifyFile("a.elf", 8) == FileCategory::Homebrew, "homebrew");
    TEST_ASSERT(b.classifyFile("a.zip", 8) == FileCategory::Unknown && b.classifyFile("noext", 8) == FileCategory::Unknown &&
                b.classifyFile("dot.", 8) == FileCategory::Unknown, "unknown");
    {
        /* Every extension the build plays or shows, in each list. */
        static const char *const video[] = {"mkv", "mp4", "mov", "m4v", "avi", "webm", "ts", "m2ts", "mpg", "mpeg",
            "wmv", "flv", "asf", "wm", "rm", "rmvb", "ogv", "dv", "mxf", "mts", "vob", "m2v", "3gp", "3g2", "mp2",
            "f4v", "ivf", "obu"};
        static const char *const audio[] = {"mp3", "flac", "wav", "aac", "m4a", "ogg", "opus", "oga", "mka", "m4b",
            "wma", "ac3", "eac3", "dts", "dtshd", "thd", "mlp", "mpa", "ape", "wv", "tta", "tak", "shn", "aif",
            "aiff", "au", "caf", "w64", "dsf", "dff", "amr", "awb", "mpc", "voc", "ra", "oma", "aa3", "at9", "gsm",
            "qoa"};
        static const char *const image[] = {"jpg", "jpeg", "png", "bmp", "webp"};
        static const char *const docs[] = {"srt", "ass", "ssa", "vtt", "sub", "smi", "sami", "mpl", "jss", "rt",
            "stl", "txt", "log", "md", "nfo", "ini", "cfg", "json", "csv"};
        static const char *const disc[] = {"iso", "img"};
        static const char *const brew[] = {"elf", "bin", "sprx"};
        struct { const char *const *ext; size_t n; FileCategory want; } groups[] = {
            {video, sizeof video / sizeof *video, FileCategory::Video},
            {audio, sizeof audio / sizeof *audio, FileCategory::Audio},
            {image, sizeof image / sizeof *image, FileCategory::Image},
            {docs, sizeof docs / sizeof *docs, FileCategory::Document},
            {disc, sizeof disc / sizeof *disc, FileCategory::DiscImage},
            {brew, sizeof brew / sizeof *brew, FileCategory::Homebrew},
        };
        for (const auto &g : groups)
            for (size_t i = 0; i < g.n; ++i)
                TEST_ASSERT(b.classifyFile(std::string("f.") + g.ext[i], 8) == g.want, g.ext[i]);
    }
    TEST_ASSERT(!std::strcmp(b.getFileCategoryLabel(FileCategory::Folder), "FOLDER") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::Video), "VIDEO") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::Audio), "AUDIO") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::Image), "IMAGE") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::Document), "DOCUMENT") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::DiscImage), "DISC IMAGE") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::Homebrew), "HOMEBREW") &&
                !std::strcmp(b.getFileCategoryLabel(FileCategory::Unknown), "FILE"), "labels");
    TEST_PASS();
}

static void fs_listing(void)
{
    TEST_START("File browser: listing, sorting, hidden, symlinks");
    rmTree(FX "/b");
    mkdirs(FX "/b/c folder/deeper");
    mkdirs(FX "/b/Dfolder");
    mkdirs(FX "/b/$RECYCLE.BIN");
    mkdirs(FX "/b/System Volume Information");
    writeFile(FX "/b/b.mkv", "v");
    writeFile(FX "/b/A.txt", "t");
    writeFile(FX "/b/.hidden", "h");
    writeFile(FX "/b/c folder/deep.mkv", "v");
    if (symlink(FX "/b/c folder", FX "/b/link") != 0 || symlink(FX "/b/none", FX "/b/dead") != 0) {
        TEST_FAIL("symlinks");
        return;
    }

    FileSystemBrowser b;
    TEST_ASSERT(b.getCurrentPath().empty() && b.getSources().size() == 2, "starts at the source picker");
    b.setCurrentPath(FX "/b");
    const auto &e = b.getEntries();
    TEST_ASSERT(e.size() == 6, "hidden, recycle bin and volume info left out");
    TEST_ASSERT(e[0].name == "c folder" && e[1].name == "Dfolder" && e[2].name == "link" &&
                e[3].name == "A.txt" && e[4].name == "b.mkv" && e[5].name == "dead", "folders first, then A-z ignoring case");
    TEST_ASSERT(find(b, "link")->category == FileCategory::Folder && find(b, "link")->directoryType == 4, "link to a folder");
    TEST_ASSERT(find(b, "dead")->category == FileCategory::Unknown, "broken link");
    TEST_ASSERT(find(b, "b.mkv")->category == FileCategory::Video && b.getFullPath(4) == FX "/b/b.mkv", "full path");
    TEST_ASSERT(b.getEntryCount() == 6 && b.getEntry(5) && !b.getEntry(6) && b.getFullPath(6).empty(), "bounds");

    b.setSortFoldersFirst(false);
    b.refresh();
    TEST_ASSERT(e[0].name == "A.txt" && e[1].name == "b.mkv" && e[2].name == "c folder" && e[3].name == "dead",
                "plain A-z");
    b.setSortFoldersFirst(true);

    TEST_ASSERT(b.navigateInto("c folder") && b.getCurrentPath() == FX "/b/c folder" && b.getEntryCount() == 2, "into");
    TEST_ASSERT(b.navigateUp() && b.getCurrentPath() == FX "/b", "up");

    /* Search: recursive, names shown with their folder. */
    b.search("MKV");
    TEST_ASSERT(b.isSearching() && b.getSearchQuery() == "MKV", "searching");
    TEST_ASSERT(find(b, "b.mkv") && find(b, "c folder/deep.mkv"), "found at both depths");
    b.search("folder");
    TEST_ASSERT(find(b, "c folder") && find(b, "Dfolder"), "folders match");
    TEST_ASSERT(b.navigateInto("c folder") && b.getCurrentPath() == FX "/b/c folder" && !b.isSearching(),
                "open a found folder");
    b.navigateUp();
    b.search("zzz");
    TEST_ASSERT(b.getEntryCount() == 0, "nothing");
    b.clearSearch();
    TEST_ASSERT(!b.isSearching(), "cleared");

    /* Deeper than five levels is not searched. */
    mkdirs(FX "/b/Dfolder/1/2/3/4/5/6");
    writeFile(FX "/b/Dfolder/1/2/3/4/5/6/far.mkv", "v");
    writeFile(FX "/b/Dfolder/1/2/3/4/near.mkv", "v");
    b.search("far.mkv");
    TEST_ASSERT(b.getEntryCount() == 0, "too deep");
    b.search("near.mkv");
    TEST_ASSERT(b.getEntryCount() == 1, "five levels down is found");
    b.clearSearch();

    /* At most 256 rows. */
    mkdirs(FX "/b/many");
    for (int i = 0; i < 300; i++) writeFile(FX "/b/many/f" + std::to_string(i) + ".txt", "");
    b.setCurrentPath(FX "/b/many");
    TEST_ASSERT(b.getEntryCount() == 256, "listing capped");
    b.search("f");
    TEST_ASSERT(b.getEntryCount() == 255, "search capped");
    b.clearSearch();

    b.setCurrentPath(FX "/b/gone");
    TEST_ASSERT(b.getEntryCount() == 0 && b.getCurrentPath() == FX "/b/gone", "missing folder outside a source");
    b.setCurrentPath("/tmp");
    TEST_ASSERT(b.navigateUp() && b.getCurrentPath().empty(), "up from a top folder: the picker");
    rmTree(FX "/b");
    TEST_PASS();
}

static void fs_sources(void)
{
    TEST_START("File browser: sources, drives, last folder");
    FileSystemBrowser b;
    b.refresh();
    TEST_ASSERT(b.getEntryCount() == 2 && b.getEntries()[0].name == "USB DRIVE" &&
                b.getEntries()[1].name == "INTERNAL STORAGE", "picker rows");
    TEST_ASSERT(b.getFullPath(0) == "/mnt/usb0" && b.getFullPath(1) == "/data", "picker paths");
    TEST_ASSERT(!b.navigateUp(), "nothing above the picker");
    TEST_ASSERT(!b.navigateInto("NOT A SOURCE"), "unknown source");
    TEST_ASSERT(b.navigateInto("INTERNAL STORAGE") && b.getCurrentPath() == "/data", "into a source");
    TEST_ASSERT(b.navigateUp() && b.getCurrentPath().empty(), "source root: back to the picker");
    TEST_ASSERT(b.navigateToSource(0) && b.getCurrentPath() == "/mnt/usb0" && !b.navigateToSource(5), "by index");
    TEST_ASSERT(b.navigateUp() && b.getCurrentPath().empty(), "drive root: back to the picker (one drive)");

    /* A subfolder that is gone falls back to its source's root. */
    b.setCurrentPath("/mnt/usb0/Films/gone");
    TEST_ASSERT(b.getCurrentPath() == "/mnt/usb0" && b.getEntryCount() == 0, "fallback to the source root");
    b.setCurrentPath("/data/evoplayer/x");
    TEST_ASSERT(b.getCurrentPath() == "/data", "internal storage too");

    TEST_ASSERT(b.usbMountOf("/mnt/usb1/Films/a.mkv") == "/mnt/usb1" && b.usbMountOf("/mnt/ext0") == "/mnt/ext0", "mount of a path");
    TEST_ASSERT(b.usbMountOf("/mnt/usb10/x").empty() && b.usbMountOf("/tmp/x").empty(), "not a mount");
    TEST_ASSERT(b.usbMountOf("ntfs://vol/a/b") == "ntfs://vol" && b.usbMountOf("ntfs://vol") == "ntfs://vol", "NTFS volume");
    TEST_ASSERT(b.isUsbPath("/mnt/usb") && b.isUsbPath("/mnt/usb3/x") && !b.isUsbPath("/tmp"), "usb paths");
    TEST_ASSERT(b.usbMountLabel("/mnt/usb2") == "USB DRIVE (usb2)" && b.usbMountLabel("/mnt/ext1") == "M.2 STORAGE (ext1)",
                "drive labels");
    TEST_ASSERT(b.usbMountLabel("ntfs://Movies") == "NTFS DRIVE (Movies)", "NTFS label");
    TEST_ASSERT(b.usbMounts().empty() && b.usbHome() == "/mnt/usb0", "no drives here: usb0");

    /* The list of drives, when asked for directly, is empty here. */
    b.setCurrentPath("/mnt/usb");
    TEST_ASSERT(b.getEntryCount() == 0, "no drives listed");
    b.search("x");
    TEST_ASSERT(b.getEntryCount() == 0, "search across no drives");
    TEST_ASSERT(!b.navigateInto("USB DRIVE (usb1)"), "no such drive");
    b.clearSearch();
    TEST_ASSERT(b.navigateUp() && b.getCurrentPath().empty(), "up from the drive list");
    b.search("x");                                 /* search from the picker: every source */
    TEST_ASSERT(b.getEntryCount() == 0 && b.getCurrentPath().empty(), "picker search");
    b.clearSearch();

    /* Last folder: only a safe path is saved; a missing one is not restored. */
    if (!getenv("EVO_DATA_DIR_OVERRIDE")) {
        setenv("EVO_DATA_DIR_OVERRIDE", "/tmp/evo_test_data", 1);
        evo_data_path_rebind();
    }
    mkdir(evo_data_path(""), 0755);
    std::remove(evo_data_path("evo_last_folder.cfg"));
    mkdirs(FX "/safe");
    b.setCurrentPath(FX "/safe");
    b.saveLastFolder();
    TEST_ASSERT(!exists(evo_data_path("evo_last_folder.cfg")), "an outside folder is not saved");
    b.setCurrentPath("/mnt/usb0");
    b.saveLastFolder();
    TEST_ASSERT(readFile(evo_data_path("evo_last_folder.cfg")) == "/mnt/usb0\n", "saved");
    b.setCurrentPath(FX "/safe");
    b.loadLastFolder();
    TEST_ASSERT(b.getCurrentPath().empty(), "the drive is not there: the picker");
    writeFile(evo_data_path("evo_last_folder.cfg"), FX "/safe\r\n");
    b.loadLastFolder();
    TEST_ASSERT(b.getCurrentPath().empty(), "an outside folder is never restored");
    std::remove(evo_data_path("evo_last_folder.cfg"));
    b.loadLastFolder();
    TEST_ASSERT(b.getCurrentPath().empty(), "no file");
    TEST_PASS();
}

static void ft_copy(void)
{
    TEST_START("File ops: copy, collisions, folders");
    rmTree(FX "/t");
    mkdirs(FX "/t/src/tree/sub");
    mkdirs(FX "/t/src/tree/$RECYCLE.BIN");
    mkdirs(FX "/t/src/empty");
    mkdirs(FX "/t/dst");
    writeFile(FX "/t/src/a.txt", "hello");
    writeFile(FX "/t/src/tree/one.txt", "1");
    writeFile(FX "/t/src/tree/.dot", "dot");
    writeFile(FX "/t/src/tree/sub/two.txt", "22");
    writeFile(FX "/t/src/tree/$RECYCLE.BIN/junk", "j");
    struct timeval tv[2] = {{1000000000, 0}, {1000000000, 0}};
    utimes(FX "/t/src/a.txt", tv);

    FileTransferService t;
    TEST_ASSERT(t.getCollisionAction() == CollisionAction::AutoRename, "default: rename");
    TEST_ASSERT(!t.startCopy("", FX "/t/dst") && !t.startCopy(FX "/t/src/a.txt", "") &&
                !t.startCopy(FX "/t/src/none", FX "/t/dst"), "refused");
    TEST_ASSERT(t.startCopy(FX "/t/src/a.txt", FX "/t/dst") && waitDone(t), "copy a file");
    TransferProgress p = t.getProgress();
    TEST_ASSERT(p.status == TransferStatus::Completed && p.opType == FileOpType::Copy && p.progressPercent == 100.0 &&
                p.totalFiles == 1 && p.bytesTransferred == 5, "progress");
    TEST_ASSERT(readFile(FX "/t/dst/a.txt") == "hello", "content");
    struct stat st;
    TEST_ASSERT(stat(FX "/t/dst/a.txt", &st) == 0 && st.st_mtime == 1000000000, "time kept");

    TEST_ASSERT(t.startCopy(FX "/t/src/a.txt", FX "/t/dst") && waitDone(t) &&
                t.startCopy(FX "/t/src/a.txt", FX "/t/dst") && waitDone(t), "twice more");
    TEST_ASSERT(exists(FX "/t/dst/a (1).txt") && exists(FX "/t/dst/a (2).txt"), "renamed: a (1), a (2)");

    writeFile(FX "/t/src/a.txt", "changed");
    t.setCollisionAction(CollisionAction::Skip);
    TEST_ASSERT(t.startCopy(FX "/t/src/a.txt", FX "/t/dst") && waitDone(t) &&
                t.getProgress().status == TransferStatus::Completed, "skip");
    TEST_ASSERT(readFile(FX "/t/dst/a.txt") == "hello", "skipped: old content kept");
    t.setCollisionAction(CollisionAction::Overwrite);
    TEST_ASSERT(t.startCopy(FX "/t/src/a.txt", FX "/t/dst") && waitDone(t), "overwrite");
    TEST_ASSERT(readFile(FX "/t/dst/a.txt") == "changed", "overwritten");
    t.setCollisionAction(CollisionAction::AutoRename);

    TEST_ASSERT(t.startCopy(FX "/t/src/tree", FX "/t/dst") && waitDone(t), "copy a folder");
    p = t.getProgress();
    TEST_ASSERT(p.status == TransferStatus::Completed && p.totalBytes == 6, "folder bytes (recycle bin left out)");
    TEST_ASSERT(readFile(FX "/t/dst/tree/one.txt") == "1" && readFile(FX "/t/dst/tree/.dot") == "dot" &&
                readFile(FX "/t/dst/tree/sub/two.txt") == "22" && !exists(FX "/t/dst/tree/$RECYCLE.BIN"),
                "tree, dotfiles kept");
    TEST_ASSERT(t.startCopy(FX "/t/src/tree", FX "/t/dst") && waitDone(t), "again: merged");
    TEST_ASSERT(exists(FX "/t/dst/tree/one (1).txt") && exists(FX "/t/dst/tree/sub/two (1).txt"), "files renamed inside");

    TEST_ASSERT(t.startCopy(FX "/t/src/empty", FX "/t/dst") && waitDone(t), "empty folder");
    p = t.getProgress();
    /* BUG #341: dst/empty should exist. The folder has no entries, so nothing
     * ever creates it, and the copy still says it completed. */
    TEST_ASSERT(p.status == TransferStatus::Completed && p.totalBytes == 0 && !exists(FX "/t/dst/empty"),
                "completed, but no folder made (bug #341)");

    writeFile(FX "/t/blocker", "x");             /* a file where a folder has to go */
    TEST_ASSERT(t.startCopy(FX "/t/src/a.txt", FX "/t/blocker/sub") && waitDone(t), "start");
    p = t.getProgress();
    TEST_ASSERT(p.status == TransferStatus::Failed && p.errorMessage.compare(0, 16, "Operation failed") == 0, "failed");
    t.resetStatus();
    TEST_ASSERT(t.getProgress().status == TransferStatus::Idle, "reset");

    /* Busy and cancel: a big sparse file. */
    int fd = open(FX "/t/src/big.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { if (ftruncate(fd, 60 * 1024 * 1024) != 0) { /* ignore */ } close(fd); }
    TEST_ASSERT(t.startCopy(FX "/t/src/big.bin", FX "/t/dst"), "big copy");
    TEST_ASSERT(!t.startCopy(FX "/t/src/a.txt", FX "/t/dst") && !t.startMove(FX "/t/src/a.txt", FX "/t/dst") &&
                !t.startDelete(FX "/t/src/a.txt", false), "one at a time");
    t.resetStatus();                               /* ignored while busy */
    t.cancelTransfer();
    TEST_ASSERT(waitDone(t) && t.getProgress().status == TransferStatus::Cancelled, "cancelled");
    TEST_ASSERT(!exists(FX "/t/dst/big.bin"), "partial file removed");
    t.cancelTransfer();                            /* idle: nothing */
    rmTree(FX "/t");
    TEST_PASS();
}

static void ft_move_delete(void)
{
    TEST_START("File ops: move, delete, paste, rename, new folder");
    rmTree(FX "/m");
    mkdirs(FX "/m/src/dir/in");
    mkdirs(FX "/m/dst");
    writeFile(FX "/m/src/a.txt", "a");
    writeFile(FX "/m/src/dir/in/f.txt", "f");

    FileTransferService t;
    TEST_ASSERT(!t.startMove("", FX "/m/dst") && !t.startMove(FX "/m/none", FX "/m/dst"), "refused");
    TEST_ASSERT(t.startMove(FX "/m/src/a.txt", FX "/m/dst") && waitDone(t), "move");
    TEST_ASSERT(t.getProgress().status == TransferStatus::Completed && !exists(FX "/m/src/a.txt") &&
                readFile(FX "/m/dst/a.txt") == "a", "renamed in place");

    writeFile(FX "/m/src/a.txt", "a2");          /* the name is taken: copy, then delete */
    TEST_ASSERT(t.startMove(FX "/m/src/a.txt", FX "/m/dst") && waitDone(t), "move onto a taken name");
    TEST_ASSERT(!exists(FX "/m/src/a.txt") && readFile(FX "/m/dst/a (1).txt") == "a2" && readFile(FX "/m/dst/a.txt") == "a",
                "kept both");

    /* #340: Skip keeps the file at the destination, so the source stays too. */
    writeFile(FX "/m/src/a.txt", "a3");
    t.setCollisionAction(CollisionAction::Skip);
    TEST_ASSERT(t.startMove(FX "/m/src/a.txt", FX "/m/dst") && waitDone(t), "move with skip");
    TEST_ASSERT(readFile(FX "/m/dst/a.txt") == "a" && readFile(FX "/m/src/a.txt") == "a3",
                "skipped file kept at the source (#340)");

    /* #340, folder: the skipped file and its folder stay, the copied one goes. */
    mkdirs(FX "/m/sk/f");
    mkdirs(FX "/m/skdst/sk/f");
    writeFile(FX "/m/sk/f/old.txt", "src-old");
    writeFile(FX "/m/sk/new.txt", "new");
    writeFile(FX "/m/skdst/sk/f/old.txt", "dst-old");
    TEST_ASSERT(t.startMove(FX "/m/sk", FX "/m/skdst") && waitDone(t) &&
                t.getProgress().status == TransferStatus::Completed, "folder move with skip");
    TEST_ASSERT(readFile(FX "/m/sk/f/old.txt") == "src-old" && !exists(FX "/m/sk/new.txt") &&
                readFile(FX "/m/skdst/sk/new.txt") == "new" && readFile(FX "/m/skdst/sk/f/old.txt") == "dst-old",
                "only the copied file left the source (#340)");
    t.setCollisionAction(CollisionAction::AutoRename);

    /* #339: a folder into itself or its own subfolder is refused before
     * anything is touched (it used to copy dir into dir/in/dir and then
     * delete dir, copy included). Case and a trailing slash do not hide it. */
    TEST_ASSERT(!t.startMove(FX "/m/src/dir", FX "/m/src/dir/in"), "move into itself refused");
    TEST_ASSERT(!t.startMove(FX "/m/src/dir", FX "/m/src/dir"), "move onto itself refused");
    TEST_ASSERT(!t.startCopy(FX "/m/src/dir", FX "/m/src/DIR/in/"), "copy into itself refused");
    TEST_ASSERT(readFile(FX "/m/src/dir/in/f.txt") == "f", "folder untouched (#339)");
    TEST_ASSERT(transfer_dest_inside_source("/a/b", "/a/b/c") && transfer_dest_inside_source("/a/b/", "/a/b") &&
                !transfer_dest_inside_source("/a/b", "/a/bc") && !transfer_dest_inside_source("/a/b", "/a") &&
                !transfer_dest_inside_source("", "/a"), "inside check");

    /* Cut and paste where it already is: refused (it used to copy the files
     * next to themselves and then delete the folder, copies included). */
    if (symlink(FX "/m/src", FX "/m/lnk") != 0) { TEST_FAIL("symlink"); return; }
    writeFile(FX "/m/src/own.txt", "own");
    TEST_ASSERT(!t.startMove(FX "/m/src/dir", FX "/m/src") && !t.startMove(FX "/m/src/dir/", FX "/m//src/") &&
                !t.startMove(FX "/m//src//dir", FX "/m/src") && !t.startMove(FX "/m/src/own.txt", FX "/m/src"),
                "move into its own folder refused");
    TEST_ASSERT(!t.startMove(FX "/m/lnk/dir", FX "/m/src") && !t.startMove(FX "/m/src/dir", FX "/m/lnk"),
                "own folder through a link refused");
    TEST_ASSERT(readFile(FX "/m/src/dir/in/f.txt") == "f" && readFile(FX "/m/src/own.txt") == "own", "still there");
    TEST_ASSERT(transfer_dest_is_own_folder("/x", "/") && !transfer_dest_is_own_folder("/no/a/x", "/no") &&
                !transfer_dest_is_own_folder("/no/a/x", "/no/ab") && !transfer_dest_is_own_folder("", "/"), "own folder check");

    /* Delete. */
    mkdirs(FX "/m/del/sub");
    writeFile(FX "/m/del/sub/x", "x");
    writeFile(FX "/m/one.txt", "1");
    TEST_ASSERT(!t.startDelete("", false), "refused");
    TEST_ASSERT(t.startDelete(FX "/m/one.txt", false) && waitDone(t) && !exists(FX "/m/one.txt"), "file");
    TEST_ASSERT(t.startDelete(FX "/m/del", true) && waitDone(t) && !exists(FX "/m/del"), "folder tree");
    TransferProgress p = t.getProgress();
    TEST_ASSERT(p.status == TransferStatus::Completed && p.opType == FileOpType::Delete && p.currentItemName == "del", "progress");
    TEST_ASSERT(t.startDelete(FX "/m/del", true) && waitDone(t) && t.getProgress().status == TransferStatus::Completed,
                "already gone: done");

    /* A link inside goes, the files it points to stay; a dead link goes too. */
    mkdirs(FX "/m/del");
    mkdirs(FX "/m/keep");
    writeFile(FX "/m/keep/k", "k");
    if (symlink(FX "/m/keep", FX "/m/del/link") != 0 || symlink(FX "/m/none", FX "/m/del/dead") != 0) { TEST_FAIL("symlink"); return; }
    TEST_ASSERT(t.startDelete(FX "/m/del", true) && waitDone(t) && t.getProgress().status == TransferStatus::Completed &&
                !exists(FX "/m/del") && readFile(FX "/m/keep/k") == "k", "delete does not follow links");

    /* Copy + delete move (the name is taken): same, and the dead link, which
     * was not copied, stays. */
    mkdirs(FX "/m/mv");
    mkdirs(FX "/m/dst/mv");
    writeFile(FX "/m/mv/f", "f");
    if (symlink(FX "/m/keep", FX "/m/mv/link") != 0 || symlink(FX "/m/none", FX "/m/mv/dead") != 0) { TEST_FAIL("symlink"); return; }
    TEST_ASSERT(t.startMove(FX "/m/mv", FX "/m/dst") && waitDone(t) && readFile(FX "/m/dst/mv/f") == "f" &&
                readFile(FX "/m/dst/mv/link/k") == "k" && readFile(FX "/m/keep/k") == "k", "move does not empty a link's target");
    struct stat ls;
    TEST_ASSERT(!exists(FX "/m/mv/f") && lstat(FX "/m/mv/link", &ls) != 0 && lstat(FX "/m/mv/dead", &ls) == 0,
                "only what was copied left the source");

    /* Clipboard and paste. */
    writeFile(FX "/m/src/c.txt", "c");
    TEST_ASSERT(!t.hasClipboardItem() && !t.startPaste(FX "/m/dst"), "nothing to paste");
    t.copyToClipboard(FX "/m/src/c.txt", "c.txt", false);
    TEST_ASSERT(t.hasClipboardItem() && t.getClipboard().action == ClipboardAction::Copy && t.getClipboard().name == "c.txt", "copied");
    TEST_ASSERT(!t.startPaste(""), "no target");
    TEST_ASSERT(t.startPaste(FX "/m/dst") && waitDone(t) && exists(FX "/m/dst/c.txt") && exists(FX "/m/src/c.txt"), "pasted copy");
    TEST_ASSERT(t.hasClipboardItem(), "copy stays on the clipboard");
    t.cutToClipboard(FX "/m/src/c.txt", "c.txt", false);
    TEST_ASSERT(t.getClipboard().action == ClipboardAction::Cut, "cut");
    TEST_ASSERT(t.startPaste(FX "/m/dst") && waitDone(t) && !exists(FX "/m/src/c.txt") && exists(FX "/m/dst/c (1).txt"),
                "pasted move");
    TEST_ASSERT(!t.hasClipboardItem(), "cut is used up");
    t.cutToClipboard(FX "/m/src/none.txt", "none.txt", false);
    TEST_ASSERT(!t.startPaste(FX "/m/dst"), "cut of a missing file");
    t.clearClipboard();
    TEST_ASSERT(!t.hasClipboardItem() && t.getClipboard().path.empty(), "cleared");

    /* Rename and new folder. */
    TEST_ASSERT(!t.renameItem("", "x") && !t.renameItem(FX "/m/dst/a.txt", ""), "rename refused");
    TEST_ASSERT(t.renameItem(FX "/m/dst/a.txt", "renamed.txt") && exists(FX "/m/dst/renamed.txt"), "renamed");
    TEST_ASSERT(!t.renameItem(FX "/m/dst/missing.txt", "x.txt"), "missing");
    writeFile(FX "/m/dst/other.txt", "other");
    TEST_ASSERT(!t.renameItem(FX "/m/dst/renamed.txt", "other.txt") && errno == EEXIST &&
                readFile(FX "/m/dst/other.txt") == "other" && exists(FX "/m/dst/renamed.txt"), "taken name refused");
    TEST_ASSERT(t.renameItem(FX "/m/dst/other.txt", "Other.TXT") && readFile(FX "/m/dst/Other.TXT") == "other", "case only");
    writeFile(FX "/m/dst/other.txt", "second");
    TEST_ASSERT(!t.renameItem(FX "/m/dst/other.txt", "Other.TXT") && readFile(FX "/m/dst/Other.TXT") == "other",
                "case only, but both exist");
    TEST_ASSERT(!t.createDirectory("", "x") && !t.createDirectory(FX "/m", ""), "folder refused");
    TEST_ASSERT(t.createDirectory(FX "/m", "made") && exists(FX "/m/made"), "folder made");
    TEST_ASSERT(t.createDirectory(FX "/m", "made"), "already there is fine");
    TEST_ASSERT(!t.createDirectory(FX "/m/nope/deeper", "x"), "parent missing");
    rmTree(FX "/m");
    TEST_PASS();
}

extern "C" void test_cov_files(void)
{
    printf("\n[files]\n");
    mkdirs(FX);
    fs_classify();
    fs_listing();
    fs_sources();
    ft_copy();
    ft_move_delete();
    rmTree(FX);
}
