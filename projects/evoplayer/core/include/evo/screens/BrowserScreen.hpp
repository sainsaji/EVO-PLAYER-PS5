#ifndef EVO_BROWSER_SCREEN_HPP
#define EVO_BROWSER_SCREEN_HPP

#include "evo/screens/StatefulScreen.hpp"
#include "evo/fsm/StateMachine.hpp"
#include "evo/interfaces/IMediaMetadataService.hpp"
#include "evo/interfaces/IFileSystemBrowser.hpp"
#include <memory>
#include <string>
#include <vector>

namespace evo {

struct NetListJob;

/**
 * @brief Discrete functional states for storage browsing and media inspection.
 */
enum class BrowserScreenState : int {
    Browsing = 0,
    ProbingMedia = 1,
    Searching = 2
};

/**
 * @brief Discrete trigger events for the browser state machine.
 */
enum class BrowserScreenEvent : int {
    CursorMoved = 0,
    SettleTriggered = 1,
    StartSearch = 2,
    FinishSearch = 3
};

enum class BrowserFocusPane : int {
    Sidebar = 0,
    Grid = 1,
    Filter = 2
};

struct BrowserItem {
    std::string name;
    std::string fullPath;
    FileCategory category = FileCategory::Unknown;
    int progress = -1;
    double lastPos = 0.0;
    double duration = 0.0;
    bool isFavorite = false;
    std::string detail;
    std::string badge;
    std::string iconPath;
    int statusKind = 0;          // 0 none, 1 checking, 2 online, 3 offline (#226)
    std::string statusText;
    std::string artPath;         // network sidecar image on the server, empty = none (#230)
    std::string artKey;
};

class BrowserScreen : public StatefulScreen {
public:
    BrowserScreen();
    ~BrowserScreen() override = default;

    // --- IStatefulFeature ---
    IStateMachine* getStateMachine() override { return &m_browserFsm; }
    const IStateMachine* getStateMachine() const override { return &m_browserFsm; }

    BrowserScreenState getBrowserState() const {
        return m_browserFsm.getCurrentState();
    }

    ScreenId getScreenId() const override { return ScreenId::UsbBrowser; }
    void onEnter() override;
    void onExit() override;
    bool handleInput(uint32_t pressed, uint32_t held, uint32_t released) override;
    void update(double deltaMs) override;
    void render(uint32_t* framebuffer, int width, int height) override;
    void resetSelection();
    void setSource(int sourceIndex);
    void setSearchQuery(const std::string& query);
    void handleAddFtpHost(const std::string& hostStr);
    void handleAddSmbHost(const std::string& hostStr);
    void handleEditSmbHost(const std::string& hostStr);
    void handleEditFtpHost(const std::string& hostStr);
    void handleRenameShare(const std::string& nameStr);
    void handleActionRename(const std::string& newName);
    void handleActionNewFolder(const std::string& folderName);

private:
    void initBrowserStateMachine();
    void rebuildItems();
    void addRecordingItems();   /* source 5: the PS5's own video captures */
    void navigate(int delta);
    void jumpPage(int direction);
    void jumpLetter(int direction);
    void activateSelection();
    void activateSidebar(bool focusGrid = true);
    void applyFolderFilter();
    void applyFilterChange();
    std::string filterScopeKey() const;
    void openSearch();
    void openActionMenu();
    void performAction(int actionIndex);
    void openEditShareKeyboard(const std::string& shareId);
    void openServerMenu(const std::string& shareId, const std::string& shareName);
    void performServerAction(int actionIndex);

    StateMachine<BrowserScreenState, BrowserScreenEvent> m_browserFsm;

    BrowserFocusPane m_focusPane = BrowserFocusPane::Grid;
    int m_sidebarIndex = 0;
    int m_activeSource = 0; // 0: USB Drive, 1: Internal, 2: Favorites, 3: Recent Media
    /*
     * Folder filter. m_folderCats holds the categories that actually have
     * files in the folder in view, so a chip can never produce an empty grid,
     * and it is left empty when there is nothing to choose between - one kind
     * of file, or none - which hides the row entirely. m_filterIndex is 0 for
     * "All" and otherwise indexes m_folderCats; m_filterScope records which
     * folder that choice belongs to, so walking into another one resets it.
     */
    std::vector<int> m_folderCats;
    int m_filterIndex = 0;
    std::string m_filterScope;
    int m_categoryFilter = -1; // derived from m_filterIndex; -1 = All
    std::vector<BrowserItem> m_items;
    std::string m_searchQuery;
    bool m_isSearching = false;

    int m_selectedIndex = 0;
    /* #214: item last sent to playback; onEnter puts the cursor back on it. */
    std::string m_returnFocusPath;
    int m_scrollOffset = 0;
    double m_settleMs = 0.0;
    MediaMetadataInfo m_cachedMetadata;
    char m_formattedPath[256];
    char m_rowDurations[16][32];
    char m_insName[128];
    char m_insKind[32];
    char m_insExt[16];
    char m_statusRes[64];
    char m_statusVCodec[64];
    char m_statusACodec[64];
    char m_statusDuration[32];
    char m_statusSize[32];

    std::string m_networkShareId;
    std::string m_networkRemotePath = "/";
    std::string m_networkEmptyTitle;
    std::string m_networkEmptyHint;

    /*
     * Network listings run on a worker (#224): the UI thread never waits on a
     * server. One request is in flight at a time; m_netKey names the folder it
     * is for, so a result that arrives after the user has moved on is dropped.
     */
    enum class NetListState { Idle, Loading, Ready, Failed };
    NetListState m_netState = NetListState::Idle;
    std::string m_netKey;
    std::shared_ptr<NetListJob> m_netJob;
    std::vector<BrowserEntry> m_netEntries;
    std::string m_netError;
    double m_netElapsedMs = 0.0;
    void pollNetList(double deltaMs);
    void startNetJob();

    /* Server status chips (#226): one probe at a time on the same worker rule. */
    void pollServerStatus(double deltaMs);

    // File operations & Action menu
    bool m_actionMenuOpen = false;
    int m_actionMenuFocused = 0;
    bool m_showDeleteConfirm = false;
    int m_deleteConfirmButton = 0;
    bool m_showTransferDialog = false;

    // Network share management & server options menu
    bool m_serverMenuOpen = false;
    int m_serverMenuFocused = 0;
    // #233: Square on a Recent entry - remove it, or clear the whole list (asks twice).
    bool m_recentMenuOpen = false;
    int m_recentMenuFocused = 0;
    bool m_recentClearArmed = false;
    std::string m_recentMenuPath;
    std::string m_recentMenuName;
    void performRecentAction(int actionIndex);
    std::string m_serverMenuShareId;
    std::string m_serverMenuShareName;
    bool m_removeShareConfirmOpen = false;
    int m_removeShareConfirmButton = 0;
    std::string m_removeShareId;
    std::string m_removeShareName;
    std::string m_editingShareId;
    std::string m_actionTargetName;
    std::string m_actionTargetPath;
    std::string m_pendingForgetPath;   // #233: a delete in flight; dropped from Recent when it completes
    bool m_actionTargetIsDir = false;
    char m_transferTitleBuf[64];
    char m_transferDetailBuf[256];
    char m_actionTargetSubBuf[64];
    char m_actionClipboardBuf[128];
    char m_transferSpeedBuf[32];
    char m_transferBytesBuf[64];
    char m_transferEtaBuf[64];
    char m_transferPercentBuf[16];
    char m_transferSrcBuf[256];
    char m_transferDstBuf[256];
};

} // namespace evo

#endif // EVO_BROWSER_SCREEN_HPP
