#include "minecraft_launch.h"
#include "i18n.h"

#include "app_globals.h"
#include "crash_report.h"
#include "launch_internal.h"
#include "loader.h"
#include "loader_common.h"
#include "launch_diagnostics.h"
#include "neoforge.h"
#include "launcher_common.h"
#include "mod_defaults.h"
#include "mods_browser.h"
#include "profiles.h"
#include "runtime_manager.h"
#include "telemetry.h"

#include <jni.h>
#include <roapi.h>
#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <errno.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.applicationmodel.core.h>
#include <windows.foundation.h>
#include <windows.foundation.collections.h>
#include <windows.ui.core.h>

#include "third_party/miniz/miniz.h"

using i18n::Tr;
using i18n::TrFormat;

using namespace Microsoft::WRL;
using Microsoft::WRL::Wrappers::HStringReference;
using namespace ABI::Windows::ApplicationModel::Core;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Foundation::Collections;
using namespace ABI::Windows::UI::Core;

typedef jint(JNICALL* JNI_CreateJavaVM_t)(JavaVM**, void**, void*);

// hotspot allows one vm per process and refuses forever after DestroyJavaVM, so a failed launch
// leaves the process unable to start anything else. JNI_CreateJavaVM answers -1 or -5 and the
// user just sees a launch that did nothing
static bool g_embeddedJvmUsed = false;

bool EmbeddedJvmAlreadyUsed() {
    return g_embeddedJvmUsed;
}

static void DestroyEmbeddedJvm(JavaVM*& vm, JNIEnv*& env) {
    if (!vm) return;
    vm->DestroyJavaVM();
    vm = nullptr;
    env = nullptr;
    WriteLog(L"Embedded JVM destroyed after launch preparation failure");
}

// Verify that a directory is writable by creating and removing a uniquely named probe file.
// This is diagnostic only: a failed probe is logged but does not change launch behavior.
static bool ProbeDirectoryWriteAccess(const std::wstring& directory, const wchar_t* label) {
    const DWORD attrs = GetFileAttributesW(directory.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        WriteLogF(L"Temp directory probe [%s]: GetFileAttributes failed path=%s winerr=%u",
            label, directory.c_str(), error);
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        WriteLogF(L"Temp directory probe [%s]: path is not a directory path=%s attrs=0x%08X",
            label, directory.c_str(), attrs);
        return false;
    }

    const std::wstring probePath = directory + L"\\.java-uwp-write-test-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L".tmp";

    CREATEFILE2_EXTENDED_PARAMETERS createParams = {};
    createParams.dwSize = sizeof(createParams);
    createParams.dwFileAttributes = FILE_ATTRIBUTE_TEMPORARY;
    createParams.dwFileFlags = FILE_FLAG_DELETE_ON_CLOSE;
    HANDLE file = CreateFile2(
        probePath.c_str(),
        GENERIC_WRITE | DELETE,
        0,
        CREATE_NEW,
        &createParams);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        WriteLogF(L"Temp directory probe [%s]: CreateFile2 failed path=%s winerr=%u",
            label, probePath.c_str(), error);
        return false;
    }

    const char marker = 'x';
    DWORD written = 0;
    const BOOL writeOk = WriteFile(file, &marker, 1, &written, nullptr);
    const DWORD writeError = writeOk ? ERROR_SUCCESS : GetLastError();
    const BOOL flushOk = writeOk ? FlushFileBuffers(file) : FALSE;
    const DWORD flushError = flushOk ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    // FILE_FLAG_DELETE_ON_CLOSE normally removes the file; this is a harmless fallback.
    DeleteFileW(probePath.c_str());

    const bool ok = writeOk && written == 1 && flushOk;
    WriteLogF(L"Temp directory probe [%s]: %s path=%s bytes=%u writeErr=%u flushErr=%u",
        label, ok ? L"PASS" : L"FAIL", directory.c_str(), written, writeError, flushError);
    return ok;
}
