#pragma once

#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

#include <windows.system.h>
#include <windows.ui.core.h>

#include "auth_ui_state.h"
#include "minecraft_auth.h"
#include "minecraft_launch.h"

class AuthScreenRenderer;

enum class MainMenuAction {
    Play,
    RepairDownloads,
    SignOut
};

bool CoreWindowAcceptsInput();

// The launcher draws its own pointer, so the console arrow is kept hidden. It is
// brought back only while another surface (the on-screen keyboard) needs a
// system pointer on top of the launcher.
void SetShellPointerCursorHidden(bool hidden);
bool AnyVirtualKeyDown(
    ABI::Windows::UI::Core::ICoreWindow* window,
    std::initializer_list<ABI::Windows::System::VirtualKey> keys);

void ProcessAuthUiEvents();

void RenderAuth(AuthScreenRenderer* renderer, const AuthUiState& state);
void SleepWithAuthUi(AuthScreenRenderer* renderer, AuthUiState& state, int milliseconds);
void RenderPreparationProgress(
    AuthScreenRenderer* renderer,
    AuthUiState& state,
    const wchar_t* status,
    const wchar_t* detail,
    float progress);

bool RunLaunchTaskWithLiveUi(
    AuthScreenRenderer* renderer,
    AuthUiState& state,
    const std::vector<std::wstring>& launchLogPaths,
    const std::wstring& loaderLabel,
    const std::function<bool(LaunchProgressCallback progress)>& launchTask);

MainMenuAction ShowMainMenu(
    ABI::Windows::UI::Core::ICoreWindow* window,
    const LaunchAuthConfig& authConfig,
    const std::wstring& runtimeRoot);

bool ResolveLaunchAuthConfig(
    ABI::Windows::UI::Core::ICoreWindow* window,
    LaunchAuthConfig& out);
