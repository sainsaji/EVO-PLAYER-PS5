#ifndef EVO_I_FILE_TRANSFER_SERVICE_HPP
#define EVO_I_FILE_TRANSFER_SERVICE_HPP

#include <string>
#include <cstdint>

namespace evo {

enum class FileOpType {
    None,
    Copy,
    Move,
    Delete,
    Rename,
    CreateFolder
};

enum class TransferStatus {
    Idle,
    Scanning,
    Transferring,
    Completed,
    Failed,
    Cancelled
};

enum class CollisionAction {
    Overwrite,
    Skip,
    AutoRename
};

struct TransferProgress {
    FileOpType opType = FileOpType::None;
    TransferStatus status = TransferStatus::Idle;
    std::string currentItemName;
    std::string currentSourcePath;
    std::string currentDestPath;
    uint64_t bytesTransferred = 0;
    uint64_t totalBytes = 0;
    uint32_t filesTransferred = 0;
    uint32_t totalFiles = 0;
    double currentSpeedBps = 0.0;
    double progressPercent = 0.0;
    int estimatedSecondsRemaining = 0;
    std::string errorMessage;
};

enum class ClipboardAction {
    None,
    Copy,
    Cut
};

struct ClipboardItem {
    std::string path;
    std::string name;
    bool isDirectory = false;
    ClipboardAction action = ClipboardAction::None;
};

/*
 * #339: is `dstDir` the folder `src` itself, or somewhere inside it? A copy or
 * move there would copy the tree into itself, and a move then deletes the
 * source with the copy in it. Compared without case (exFAT on USB ignores it)
 * and without trailing slashes; a false "inside" only refuses a paste, a
 * false "outside" loses files.
 */
inline bool transfer_dest_inside_source(const std::string& src, const std::string& dstDir) {
    auto trim = [](const std::string& p) {
        size_t n = p.size();
        while (n > 1 && p[n - 1] == '/') --n;
        return p.substr(0, n);
    };
    const std::string s = trim(src), d = trim(dstDir);
    if (s.empty() || d.size() < s.size()) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        char a = s[i], b = d[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return d.size() == s.size() || d[s.size()] == '/' || s == "/";
}

class IFileTransferService {
public:
    virtual ~IFileTransferService() = default;

    // Clipboard management
    virtual void copyToClipboard(const std::string& path, const std::string& name, bool isDir) = 0;
    virtual void cutToClipboard(const std::string& path, const std::string& name, bool isDir) = 0;
    virtual const ClipboardItem& getClipboard() const = 0;
    virtual bool hasClipboardItem() const = 0;
    virtual void clearClipboard() = 0;

    // Asynchronous transfer operations (runs on background worker thread)
    virtual bool startCopy(const std::string& srcPath, const std::string& dstDir) = 0;
    virtual bool startMove(const std::string& srcPath, const std::string& dstDir) = 0;
    virtual bool startDelete(const std::string& path, bool isDir) = 0;
    virtual bool startPaste(const std::string& targetDir) = 0;

    // Synchronous immediate operations
    virtual bool renameItem(const std::string& oldPath, const std::string& newName) = 0;
    virtual bool createDirectory(const std::string& parentDir, const std::string& folderName) = 0;

    // Progress & Control
    virtual bool isBusy() const = 0;
    virtual TransferProgress getProgress() const = 0;
    virtual void cancelTransfer() = 0;
    virtual void resetStatus() = 0;

    // Configuration / Policy
    virtual void setCollisionAction(CollisionAction action) = 0;
    virtual CollisionAction getCollisionAction() const = 0;
};

} // namespace evo

#endif // EVO_I_FILE_TRANSFER_SERVICE_HPP
