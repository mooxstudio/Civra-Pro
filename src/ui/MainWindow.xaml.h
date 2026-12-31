#pragma once

#include "MainWindow.g.h"

#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../core/asr_service.h"
#include "../core/asr_engine.h"
#include "../core/asr_mic.h"
#include "../core/i18n.h"
#include "../core/startup_reg.h"
#include "../core/update_check.h"

#include "TrayIcon.h"
#include "ImePopup.h"

namespace winrt::CivraWinUI::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();
        ~MainWindow();

        // ---- XAML 事件处理（需为 public，供 XamlTypeInfo / .g.hpp 生成代码访问）----
        void Nav_SelectionChanged(
            winrt::Microsoft::UI::Xaml::Controls::NavigationView const& sender,
            winrt::Microsoft::UI::Xaml::Controls::NavigationViewSelectionChangedEventArgs const& args);

        void MicButton_PointerPressed(
            winrt::Windows::Foundation::IInspectable const& sender,
            winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void MicButton_PointerReleased(
            winrt::Windows::Foundation::IInspectable const& sender,
            winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);

        void FileButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CopyButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SaveButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ClearButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void MicRefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ModelButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void HelpButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AboutButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void UpdateButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SponsorLinkButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void ThemeCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void SensitivityCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void LanguageCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void UiLangCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void GpuCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void MicCombo_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void GpuToggle_Toggled(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CloseToTrayToggle_Toggled(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AutoStartToggle_Toggled(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImeEnableToggle_Toggled(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImeHotkeyButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImeHotkeyResetButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QuickReplyHotkeyButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QuickReplyTextBox_TextChanged(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Controls::TextChangedEventArgs const& e);
        void QuickReplyAddButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QuickReplyDeleteButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QuickReplyResetButton_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RootGrid_KeyDown(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);

        // ---- 后台留存：关闭主界面时收进托盘，服务与识别流程照常运行 ----
        void HideToTray();
        void StartSilentToTray();          // 开机自启：静默启动到托盘（不显示窗口、不弹气泡）
        void ShowFromTray();
        void OpenSettingsPage();
        void OpenImePage();
        void RequestExit();
        // 首次运行关闭窗口时的选择框（开机自启 + 关闭到托盘），选完再决定关还是收托盘
        void ShowFirstRunTip();
        void CloseOrHideBySetting();

        // 主窗口消息钩子（GWLP_WNDPROC 子类化）：拦 WM_CLOSE、转发托盘回调
        static LRESULT CALLBACK MainWndProcHook(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    private:
        // ---- 进程内识别服务（由 asr_service 工作线程调用回调）----
        static void ServeLineBridge(const std::wstring& line);
        void HandleServeLine(const std::wstring& line);

        // ---- 识别流程 ----
        void InitMicGesture();
        void StartServe();
        void StopServe();
        void StartMic();
        void StopMic();
        void StartFile(const std::wstring& path);
        bool WaitServeEnd(int timeoutMs);
        void ResetServeCommand();
        void ResetRecognitionState();

        // ---- UI 辅助 ----
        void RunOnUi(std::function<void()> fn);
        void SetStatus(const std::wstring& text);
        void SetBusy(bool busy);
        void AppendResult(const std::wstring& text);
        void SetButtonsEnabled(bool enabled);
        void ShowInfo(const std::wstring& text);
        // 正文下方附一行「官网：<可点击地址>」的提示框（关于 / 更新提示用）
        // 不传 linkUrl 时默认显示官网；传 linkUrl 可指定其它链接（如更新提示的下载页）
        void ShowInfoWithLink(const std::wstring& text,
                              const std::wstring& linkUrl = std::wstring(),
                              const std::wstring& linkDisplay = std::wstring());
        void ShowInfoEx(const std::wstring& text, const std::wstring& linkUrl,
                        const std::wstring& linkDisplay = std::wstring());

        // ---- 设置 ----
        void LoadSettings();
        void SaveGpuSettings();
        void LoadUiLanguage();
        void ApplyUiLanguage();
        void RelocalizeLists();
        void ApplyTheme();
        bool ResolveDarkTheme() const;
        void OnSystemThemeChanged();
        void ApplyTitleBarColors(bool dark);
        void RefreshThemeCombo();
        void RefreshMicDevices();
        void RefreshGpuDevices();
        void RefreshGpuHint();
        void RefreshLanguageCombo();
        void RefreshSensitivityCombo();
        void RefreshUiLangCombo();
        void RefreshModelLabel();
        // 开关状态以注册表为准（用户可能在 Windows「设置 → 应用 → 启动」里改过）
        void RefreshAutoStartToggle();

        // ---- 侧载输入法 ----
        void LoadImeSettings();
        void SaveImeSettings();
        void RegisterImeHotkey();
        void UnregisterImeHotkey();
        void UpdateImeHotkeyUi();
        void UpdateImeQuickReplyUi();
        void SetImeEnabled(bool enabled);
        std::wstring ImeHotkeyText() const;
        static std::wstring HotkeyToText(UINT mods, UINT vk);
        void OnImeHotkeyDown();
        void OnImeHotkeyUp();
        void StartImeRecognition();
        void CheckImeReady();
        void StopImeRecording();
        void CancelImeRecognition();
        void FinalizeImeRecognition(uint64_t gen, const std::wstring& error);
        void CommitImeText();
        void InstallImeKeyboardHook();
        void UninstallImeKeyboardHook();
        void UpdateImeKeyboardHook();
        static LRESULT CALLBACK ImeKeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam);
        void SendUnicodeText(const std::wstring& text);
        void SendImeConsumedKey();
        void BeginImeHotkeyCapture(int slot);
        void EndImeHotkeyCapture();
        void OnImeHotkeyCaptured(UINT vk, UINT mods);
        void LoadSponsorImage();
        void ShowImeHotkeyCaptureError(const wchar_t* msg);
        void OnImeQuickReplyHotkey(int index);
        void ReleaseImeModifiersForInjection();
        void ResetQuickReplyDefaults();
        int QuickReplyIndexFromSender(winrt::Windows::Foundation::IInspectable const& sender);
        int QuickReplyActiveCount() const { return kImeQuickReplyBaseCount + imeQuickReplyExtraCount_; }
        winrt::Microsoft::UI::Xaml::Controls::Button QuickReplyHotkeyButtonAt(int index);
        winrt::Microsoft::UI::Xaml::Controls::TextBox QuickReplyTextBoxAt(int index);
        winrt::Microsoft::UI::Xaml::Controls::Button QuickReplyDeleteButtonAt(int index);

        // ---- 路径/模型 ----
        std::wstring FindProjectRoot();
        std::wstring ResourceDir();
        std::wstring LocaleDir();
        std::wstring ModelPickerDir();
        std::wstring FindFfmpeg();
        std::wstring FindVadModel();
        std::wstring PickDefaultModel(const std::vector<std::wstring>& models);
        void ScanModelFiles();
        void CreateStopFile();

        // ---- 赞助页 ----
        bool sponsorImageLoading_ = false;
        bool sponsorImageLoaded_ = false;

        // ---- 软件内更新（GitHub Releases，网络/下载/解压在后台线程执行）----
        void StartUpdateCheck(bool manual);
        void OnUpdateChecked(bool manual, const update_check::RemoteVersion& remote);
        void ShowUpdateDialog(const update_check::RemoteVersion& remote, bool newer);
        void BeginInAppUpdate(const update_check::RemoteVersion& remote,
                              winrt::Microsoft::UI::Xaml::Controls::ContentDialog const& dlg,
                              winrt::Microsoft::UI::Xaml::Controls::TextBlock const& progressText,
                              winrt::Microsoft::UI::Xaml::Controls::ProgressBar const& progressBar);
        std::wstring UpdateFolder() const;
        void CleanupUpdateFolderAsync();

        // ---- 状态 ----
        static MainWindow* s_instance;

        Microsoft::UI::Dispatching::DispatcherQueue dispatcher_{ nullptr };

        // ---- 后台留存（托盘）----
        winrt::event_token themeChangedToken_{};   // RootGrid.ActualThemeChanged 订阅令牌
        bool themeChangedHooked_ = false;
        int titleBarDark_ = -1;            // 最近一次写入标题栏的深浅色（-1 未写入）
        HWND hwnd_ = nullptr;              // 主窗口句柄（托盘消息目标 / 显隐控制）
        WNDPROC origWndProc_ = nullptr;    // 子类化前的窗口过程
        civra::TrayIcon tray_;
        bool hiddenToTray_ = false;        // 当前是否已收进托盘（窗口隐藏）
        bool silentStart_ = false;         // 本次是由开机自启静默启动（用户未主动打开过界面）
        bool exitRequested_ = false;       // 用户明确选择「退出」：WM_CLOSE 放行
        bool closeToTray_ = true;          // 设置项：关闭窗口时收进托盘（false = 直接退出）
        bool trayHintShown_ = false;       // 首次收进托盘时只提示一次
        bool autoStartSuppress_ = false;   // 代码回写开关状态时不响应 Toggled
        bool firstRunTipDone_ = false;     // 首次运行关闭窗口的选择框是否已经问过

        std::wstring root_;
        std::wstring modelFile_;
        std::wstring vadFile_;
        std::wstring ffmpegPath_;
        std::wstring stopFile_;
        std::vector<std::wstring> modelFiles_;

        int micDevice_ = -1;          // -1 = 系统默认
        int sensitivity_ = 1;         // 0=严格 1=标准 2=灵敏
        int language_ = 0;            // 0=自动，i>=1 = AsrLanguageTable()[i-1]
        int themeMode_ = 0;           // 0=跟随系统 1=亮 2=暗
        int uiLang_ = 0;              // 0=zh-CN 1=en-US
        std::wstring statusZh_;       // 状态栏当前文案的中文原文（切换语言时重新翻译）
        std::wstring readyStatus_;    // 最近一次 READY 的状态栏文案（模型回载后恢复显示）
        bool useGpu_ = true;
        std::wstring gpuBackend_;     // "AUTO" / "CUDA" / "Vulkan"
        int gpuDeviceIndex_ = -1;     // -1 = 自动

        // ---- 服务同步（进程内 asr_service 回调线程与 UI 线程之间）----
        std::mutex serveMutex_;
        std::condition_variable serveCv_;
        bool cmdDone_ = false;
        std::wstring resultText_;
        std::wstring errorText_;
        std::atomic<bool> serveReady_{ false };
        std::atomic<bool> serveDead_{ false };
        std::atomic<int> serveMode_{ 0 };   // 0=无 1=麦克风 2=文件
        bool serveModelLoaded_ = false;      // 服务端模型是否已加载（MODELSTATE loaded）
        bool serveMicOpen_ = false;          // 服务端麦克风是否已打开（MICSTATE open）
        std::thread worker_;
        uint64_t workerGen_ = 0;   // 麦克风/文件识别会话代号：服务重启或新会话后丢弃旧的排队回调
        bool recognizing_ = false;
        uint64_t micPressTick_ = 0;            // 本次按住的时间点，用于识别重复/残留手势
        bool dialogOpen_ = false;              // 提示框是否正在显示（ContentDialog 不可重入）
        std::atomic<bool> updateChecking_{ false };   // 版本校验是否在进行中（避免并发/重复请求）
        std::atomic<bool> updateManualWanted_{ false };  // 校验进行中用户又点了「检查更新」，结果要回显
        bool updateDownloading_ = false;              // 更新对话框正在下载/解压/启动安装程序
        std::shared_ptr<std::atomic<bool>> updateCancel_;  // 取消下载标记（工作线程与界面线程共享）

        // ---- 侧载输入法状态 ----
        // Preparing：已发起识别，等待「模型加载完成 + 麦克风打开」两个信号，浮窗显示加载图标
        enum class ImeState { Idle, Preparing, Recording, Finishing, Ready };
        ImeState imeState_ = ImeState::Idle;
        civra::ImePopup imePopup_;
        bool imeEnabled_ = true;
        UINT imeHotkeyMods_ = MOD_ALT;
        UINT imeHotkeyVk_ = 'S';
        bool imeHotkeyRegistered_ = false;
        bool imeHotkeyCapture_ = false;
        int imeHotkeyCaptureSlot_ = -1;   // 正在捕获的快捷键：0=语音输入，1~10=快捷回复
        bool imeHotkeyHeld_ = false;      // 快捷键当前是否处于按住状态（按住说话）

        static constexpr int kImeQuickReplyBaseCount = 5;   // 内置快捷回复（不可删除）
        static constexpr int kImeQuickReplyMaxExtra = 5;    // 用户最多可新增的快捷回复数量
        static constexpr int kImeQuickReplyMaxCount = kImeQuickReplyBaseCount + kImeQuickReplyMaxExtra;
        int imeQuickReplyExtraCount_ = 0;                   // 当前用户已新增的数量（0~5）
        std::wstring imeQuickReplies_[kImeQuickReplyMaxCount];
        UINT imeQuickReplyMods_[kImeQuickReplyMaxCount] = {
            MOD_ALT, MOD_ALT, MOD_ALT, MOD_ALT, MOD_ALT,
            MOD_ALT, MOD_ALT, MOD_ALT, MOD_ALT, MOD_ALT
        };
        UINT imeQuickReplyVk_[kImeQuickReplyMaxCount] = {
            '1', '2', '3', '4', '5', '6', '7', '8', '9', '0'
        };
        bool imeQuickReplyRegistered_[kImeQuickReplyMaxCount] = {
            false, false, false, false, false,
            false, false, false, false, false
        };
        std::wstring imeStopFile_;
        std::wstring imeText_;
        std::wstring imePartial_;   // 当前语音段流式识别中的临时文字
        std::thread imeWorker_;
        uint64_t imeGen_ = 0;
        bool imeDiscard_ = false;
        bool imeStartPending_ = false;    // 上一轮收尾期间按下快捷键，结束后若仍按住则开始新一轮
        HHOOK imeKeyboardHook_ = nullptr;

        // ---- 设备/GPU 缓存 ----
        std::vector<MicDevice> micDevices_;
        std::vector<GpuDeviceInfo> gpuList_;
        bool initialized_ = false;
    };
}

namespace winrt::CivraWinUI::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
