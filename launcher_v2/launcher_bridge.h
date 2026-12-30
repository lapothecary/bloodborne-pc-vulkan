#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace bb_launcher {

struct LauncherContext {
    std::filesystem::path package_dir;
    std::filesystem::path ui_dir;
    std::filesystem::path icon_png_path;
};

struct ShaderRecipeStats {
    int total = 0;
    int stages = 0;
    int gfx_psos = 0;
    int cs_psos = 0;
};

struct DlcInfo {
    std::string title_id;
    std::string status = "unknown";  // "unknown" | "builtin" | "installed" | "missing"
    std::string label;
    std::string source;
};

struct BakeProgress {
    bool running = false;
    bool finished = false;
    bool cancelled = false;
    int pct = 0;
    int done = 0;
    int total = 5761;
    std::string phase;
    std::string elapsed;
    std::string error;
};

struct UpdateProgress {
    bool checking = false;
    bool applying = false;
    bool checked = false;
    bool ok = false;
    bool up_to_date = true;
    bool restart_needed = false;
    int pct = 0;
    std::string remote_tag;
    std::string local_tag;
    std::string channel;
    std::string stage;
    std::string detail;
    std::string error;
};

struct ThdAuthProgress {
    bool signing_in = false;
    bool cancelled = false;
    bool checking = false;
    bool check_done = false;
    bool check_ok = false;
    std::string check_detail;
    std::string verify_url;
    std::string user_code;
    std::string error;
};

class LauncherBridge {
public:
    explicit LauncherBridge(LauncherContext ctx);
    ~LauncherBridge();

    // Executes a JSON RPC command from the WebView UI and returns a JSON response string.
    std::string HandleCommand(const std::string& action, const std::string& payload);

    // Native OS folder picker helper (set by platform main.cpp).
    void SetFolderPicker(std::function<std::string(const std::string& title)> picker) {
        folder_picker_ = std::move(picker);
    }

    const LauncherContext& ctx() const { return ctx_; }

    std::filesystem::path ResolveGameDir() const;
    std::filesystem::path NormalizePickedGameDir(const std::filesystem::path& p) const;
    bool IsValidGameDir(const std::filesystem::path& p) const;
    void WriteIniValue(const std::string& key, const std::string& value) const;

private:
    static bool IsManagedByRecompLauncher();
    std::filesystem::path ResolveDataDir() const;
    std::filesystem::path ResolveUserDir() const;
    std::filesystem::path ResolveModsDir(bool* is_custom = nullptr,
                                         bool* configured_missing = nullptr) const;
    void InvalidateModsOverlay() const;
    void SetCustomModsDir(const std::string& utf8_dir) const;
    std::string ReadIniValue(const std::string& key, const std::string& fallback = "") const;
    int CountCachedShaders(const std::filesystem::path& user_dir) const;
    ShaderRecipeStats ReadRecipeCatalogStats() const;
    DlcInfo ResolveAndSyncDlc(const std::filesystem::path& game_dir,
                              const std::filesystem::path& user_dir) const;
    bool TryIntegrateDlcFromDir(const std::filesystem::path& game_dir,
                                const std::filesystem::path& user_dir,
                                const std::filesystem::path& candidate_dir) const;
    std::string ReadVersionTag() const;
    std::string ResolveUpdateChannel() const;
    std::string BuildStateJson() const;
    std::string BuildSfxJson() const;
    std::string BuildHeroArtJson() const;
    std::string BuildGameFontJson() const;
    std::string BuildBgmJson(const std::string& payload) const;
    std::string BuildModsJson() const;
    std::string BuildBakeJson() const;
    std::string BuildUpdateJson() const;
    std::string BuildThdJson() const;
    std::string BuildCoopServerJson() const;
    std::filesystem::path ResolveDebugEnvPath() const;
    std::string ReadDebugEnvRaw() const;
    void WriteDebugEnvRaw(const std::string& raw) const;
    std::string BuildDebugEnvCatalogJson() const;
    std::filesystem::path FindCoopServerBinary() const;
    std::filesystem::path StageCoopServerData(const std::filesystem::path& server_dir,
                                              const std::filesystem::path& user_dir) const;
    bool StartCoopServer() const;
    bool StopCoopServer() const;
    void ToggleMod(const std::string& mod_name, bool enabled) const;
    bool ClearShaderCache() const;
    bool ResetGraphicsSafeMode() const;
    bool OpenSystemFolder(const std::string& which) const;
    bool OpenExternalUrl(const std::string& url) const;
    bool LaunchGameProcess() const;
    void StartShaderBake();
    void CancelShaderBake();
    void StartUpdateCheck();
    void StartUpdateApply();
    void StartThdSignIn();
    void CancelThdSignIn();
    void SignOutThd();
    void StartThdCheck();

    LauncherContext ctx_;
    std::function<std::string(const std::string&)> folder_picker_;

    mutable std::mutex bake_mu_;
    BakeProgress bake_{};
    std::atomic<int> bake_pid_{-1};
    std::thread bake_thread_;

    mutable std::mutex upd_mu_;
    UpdateProgress upd_{};
    std::thread upd_thread_;

    mutable std::mutex thd_mu_;
    ThdAuthProgress thd_{};
    std::atomic<int> thd_pid_{-1};
    std::thread thd_thread_;
    std::thread thd_check_thread_;

    mutable std::mutex recipe_mu_;
    mutable bool recipe_cache_valid_ = false;
    mutable uintmax_t recipe_cache_size_ = 0;
    mutable std::filesystem::file_time_type recipe_cache_mtime_{};
    mutable ShaderRecipeStats recipe_cache_stats_{};
    mutable std::atomic<bool> launched_game_{false};
    mutable std::atomic<bool> started_coop_server_{false};
};

std::string JsonEscape(const std::string& s);

}  // namespace bb_launcher
