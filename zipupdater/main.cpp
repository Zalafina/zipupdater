#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <stdio.h>
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <zlib-ng.h>
#include "mz.h"
#include "mz_os.h"
#include "mz_strm.h"
#include "mz_strm_buf.h"
#include "mz_strm_split.h"
#include "mz_zip.h"
#include "mz_zip_rw.h"

#pragma comment(lib, "zlibstatic-ng.lib")
#pragma comment(lib, "Shell32.lib")

using namespace std;
namespace fs = std::filesystem;

namespace {

constexpr wchar_t kStaleDirName[] = L"zipupdater_stale";
constexpr wchar_t kErrorLogName[] = L"zipupdater_error.log";
constexpr wchar_t kCrashReporterExeName[] = L"QKeyMapperCrashReporter.exe";
constexpr wchar_t kTempDirName[] = L"zipupdater_tempdir";
constexpr int kMainExitWaitMs = 15000;
constexpr int kCrashReporterExitWaitMs = 3000;
constexpr int kCopyRetryAttempts = 5;
constexpr int kCopyRetryIntervalMs = 200;

struct CopyReport {
    bool ok = true;
    std::wstring failedRelPath;
    std::wstring failedDestPath;
    DWORD failedErrorCode = 0;
    std::wstring failedErrorText;
    std::vector<std::wstring> hotReplacedFiles;
};

std::string ConvertWStringToUtf8(const std::wstring& wstr) {
    if (wstr.empty()) return {};
    int size_needed = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    if (size_needed <= 0) return {};
    std::string strTo(static_cast<size_t>(size_needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), static_cast<int>(wstr.size()), &strTo[0], size_needed, nullptr, nullptr);
    return strTo;
}

bool isHeadlessUiSuppressed() {
    wchar_t value[16] = {0};
    DWORD len = GetEnvironmentVariableW(L"ZIPUPDATER_NO_UI", value, static_cast<DWORD>(std::size(value)));
    return (len > 0 && value[0] == L'1');
}

void writeOptionalLastMessage(const fs::path& logDir, const std::wstring& message) {
    if (!isHeadlessUiSuppressed()) return;
    std::ofstream out(logDir / L"zipupdater_last_message.txt", std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        const std::string utf8 = ConvertWStringToUtf8(message);
        out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    }
}

void showMessage(const fs::path& logDir, const std::wstring& text, UINT iconType) {
    writeOptionalLastMessage(logDir, text);
    if (isHeadlessUiSuppressed()) {
        return;
    }
    MessageBoxW(nullptr, text.c_str(), L"ZipUpdater", iconType);
}

std::wstring formatWin32Error(DWORD errCode) {
    if (errCode == 0) return L"OK";
    LPWSTR buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(flags, nullptr, errCode, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring msg;
    if (len > 0 && buf != nullptr) {
        msg.assign(buf, len);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
    }
    if (buf != nullptr) {
        LocalFree(buf);
    }
    return msg;
}

std::wstring currentTimestampW() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::wostringstream oss;
    oss << std::setfill(L'0')
        << std::setw(4) << st.wYear << L'-'
        << std::setw(2) << st.wMonth << L'-'
        << std::setw(2) << st.wDay << L' '
        << std::setw(2) << st.wHour << L':'
        << std::setw(2) << st.wMinute << L':'
        << std::setw(2) << st.wSecond;
    return oss.str();
}

void writeErrorLog(const fs::path& exeDir, const std::wstring& stage, const CopyReport& report) {
    std::wostringstream oss;
    oss << L"[" << currentTimestampW() << L"] stage=" << stage << L"\n";
    if (!report.failedRelPath.empty()) {
        oss << L"failed_relative_path=" << report.failedRelPath << L"\n";
    }
    if (!report.failedDestPath.empty()) {
        oss << L"failed_dest_path=" << report.failedDestPath << L"\n";
    }
    oss << L"win32_error=" << report.failedErrorCode;
    if (!report.failedErrorText.empty()) {
        oss << L" (" << report.failedErrorText << L")";
    }
    oss << L"\n";
    if (!report.hotReplacedFiles.empty()) {
        oss << L"hot_replaced_before_failure=" << report.hotReplacedFiles.size() << L"\n";
    }
    oss << L"---\n";

    std::ofstream out(exeDir / kErrorLogName, std::ios::binary | std::ios::app);
    if (out.is_open()) {
        const std::string utf8 = ConvertWStringToUtf8(oss.str());
        out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    }
}

bool isLockOrAccessError(DWORD errCode) {
    return errCode == ERROR_SHARING_VIOLATION
        || errCode == ERROR_LOCK_VIOLATION
        || errCode == ERROR_ACCESS_DENIED
        || errCode == ERROR_USER_MAPPED_FILE;
}

void stripReadOnlyAttribute(const fs::path& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }
}

void removeDirectoryForce(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        stripReadOnlyAttribute(it->path());
    }
    fs::remove_all(dir, ec);
}

void cleanupStaleArtifacts(const fs::path& staleDir, const fs::path& destRoot) {
    std::error_code ec;
    if (fs::exists(staleDir, ec) && fs::is_directory(staleDir, ec)) {
        for (fs::directory_iterator it(staleDir, ec), end; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            const fs::path p = it->path();
            stripReadOnlyAttribute(p);
            DeleteFileW(p.c_str());
        }
        // Remove staleDir itself only if completely empty.
        if (fs::is_empty(staleDir, ec) && !ec) {
            fs::remove(staleDir, ec);
        }
    }

    // Best-effort cleanup of any cross-volume fallback *.zipupdater_old files in destRoot.
    if (!destRoot.empty() && fs::exists(destRoot, ec) && fs::is_directory(destRoot, ec)) {
        for (fs::directory_iterator it(destRoot, ec), end; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            const fs::path p = it->path();
            if (p.extension() == L".zipupdater_old") {
                stripReadOnlyAttribute(p);
                DeleteFileW(p.c_str());
            }
        }
    }
}

std::wstring sanitizeForFilename(const std::wstring& relPath) {
    std::wstring out;
    out.reserve(relPath.size());
    for (wchar_t ch : relPath) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            out.push_back(L'_');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

bool extractZip(const fs::path& zipFile, const fs::path& outputDir) {
    const std::string zipUtf8 = ConvertWStringToUtf8(zipFile.wstring());
    const std::string outUtf8 = ConvertWStringToUtf8(outputDir.wstring());
    if (zipUtf8.empty() || outUtf8.empty()) {
        return false;
    }

    void* reader = mz_zip_reader_create();
    if (!reader) {
        return false;
    }

    mz_zip_reader_set_encoding(reader, MZ_ENCODING_UTF8);

    int32_t err = mz_zip_reader_open_file(reader, zipUtf8.c_str());
    if (err != MZ_OK) {
        mz_zip_reader_delete(&reader);
        return false;
    }

    err = mz_zip_reader_save_all(reader, outUtf8.c_str());
    if (err == MZ_END_OF_LIST) {
        err = MZ_OK;
    }

    int32_t err_close = mz_zip_reader_close(reader);
    if (err_close != MZ_OK && err == MZ_OK) {
        err = err_close;
    }

    mz_zip_reader_delete(&reader);
    return (err == MZ_OK);
}

bool copyFileRobust(const fs::path& src,
                    const fs::path& dst,
                    const fs::path& relPath,
                    const fs::path& staleDir,
                    uint64_t& staleSeq,
                    CopyReport& report) {
    std::error_code ec;
    if (dst.has_parent_path()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
            report.ok = false;
            report.failedRelPath = relPath.generic_wstring();
            report.failedDestPath = dst.wstring();
            report.failedErrorCode = static_cast<DWORD>(ec.value());
            report.failedErrorText = formatWin32Error(report.failedErrorCode);
            return false;
        }
    }

    DWORD lastErr = 0;
    for (int attempt = 0; attempt < kCopyRetryAttempts; ++attempt) {
        stripReadOnlyAttribute(dst);
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            stripReadOnlyAttribute(dst);
            return true;
        }
        lastErr = GetLastError();
        if (!isLockOrAccessError(lastErr)) {
            break;
        }
        if (attempt + 1 < kCopyRetryAttempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kCopyRetryIntervalMs));
        }
    }

    // If the target file exists and is locked by a running image (e.g., qkeymapper_mcp.exe hosted by an AI client),
    // perform an NTFS same-volume rename-replace without killing the running process.
    const DWORD dstAttrs = GetFileAttributesW(dst.c_str());
    if (dstAttrs != INVALID_FILE_ATTRIBUTES && !(dstAttrs & FILE_ATTRIBUTE_DIRECTORY) && isLockOrAccessError(lastErr)) {
        stripReadOnlyAttribute(dst);

        std::error_code dirEc;
        fs::create_directories(staleDir, dirEc);

        const ULONGLONG tick = GetTickCount64();
        const uint64_t seq = ++staleSeq;
        const std::wstring suffix = L"." + std::to_wstring(tick) + L"." + std::to_wstring(seq);
        fs::path staleTarget = staleDir / (sanitizeForFilename(relPath.wstring()) + suffix + L".old");

        BOOL moved = FALSE;
        DWORD moveErr = 0;
        if (!dirEc) {
            moved = MoveFileExW(dst.c_str(), staleTarget.c_str(), MOVEFILE_REPLACE_EXISTING);
            if (!moved) {
                moveErr = GetLastError();
            }
        } else {
            moveErr = ERROR_NOT_SAME_DEVICE;
        }

        // Cross-volume fallback: rename within the destination file's own directory.
        if (!moved && (moveErr == ERROR_NOT_SAME_DEVICE || moveErr == ERROR_PATH_NOT_FOUND || moveErr == ERROR_ACCESS_DENIED)) {
            staleTarget = dst.parent_path() / (dst.filename().wstring() + suffix + L".zipupdater_old");
            moved = MoveFileExW(dst.c_str(), staleTarget.c_str(), MOVEFILE_REPLACE_EXISTING);
            if (!moved) {
                moveErr = GetLastError();
            }
        }

        if (moved) {
            // Best-effort schedule deletion on next reboot (succeeds when elevated; harmless if denied).
            MoveFileExW(staleTarget.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);

            BOOL copied = FALSE;
            DWORD copyErr = 0;
            for (int retry = 0; retry < 3; ++retry) {
                if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
                    stripReadOnlyAttribute(dst);
                    copied = TRUE;
                    break;
                }
                copyErr = GetLastError();
                if (retry + 1 < 3) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(150));
                }
            }

            if (copied) {
                report.hotReplacedFiles.push_back(relPath.generic_wstring());
                return true;
            }

            // Copy failed after moving original aside: roll back original so target isn't left missing.
            MoveFileExW(staleTarget.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
            lastErr = copyErr;
        } else {
            // Preserve the original copy error if rename failed with a generic error, or report moveErr if clearer.
            if (moveErr != 0) {
                lastErr = moveErr;
            }
        }
    }

    report.ok = false;
    report.failedRelPath = relPath.generic_wstring();
    report.failedDestPath = dst.wstring();
    report.failedErrorCode = lastErr;
    report.failedErrorText = formatWin32Error(lastErr);
    return false;
}

bool copyDirectoryRobust(const fs::path& source,
                         const fs::path& destination,
                         const fs::path& staleDir,
                         CopyReport& report) {
    std::error_code ec;
    if (!fs::exists(source, ec) || !fs::is_directory(source, ec)) {
        report.ok = false;
        report.failedRelPath = source.wstring();
        report.failedDestPath = destination.wstring();
        report.failedErrorCode = ERROR_PATH_NOT_FOUND;
        report.failedErrorText = formatWin32Error(ERROR_PATH_NOT_FOUND);
        return false;
    }

    fs::create_directories(destination, ec);
    if (ec) {
        report.ok = false;
        report.failedRelPath = L".";
        report.failedDestPath = destination.wstring();
        report.failedErrorCode = static_cast<DWORD>(ec.value());
        report.failedErrorText = formatWin32Error(report.failedErrorCode);
        return false;
    }

    uint64_t staleSeq = 0;
    for (fs::recursive_directory_iterator it(source, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            report.ok = false;
            report.failedRelPath = source.wstring();
            report.failedDestPath = destination.wstring();
            report.failedErrorCode = static_cast<DWORD>(ec.value());
            report.failedErrorText = formatWin32Error(report.failedErrorCode);
            return false;
        }

        const fs::path entryPath = it->path();
        const fs::path relPath = fs::relative(entryPath, source, ec);
        if (ec) {
            report.ok = false;
            report.failedRelPath = entryPath.wstring();
            report.failedDestPath = destination.wstring();
            report.failedErrorCode = static_cast<DWORD>(ec.value());
            report.failedErrorText = formatWin32Error(report.failedErrorCode);
            return false;
        }

        const fs::path dstPath = destination / relPath;
        if (it->is_directory(ec)) {
            fs::create_directories(dstPath, ec);
            if (ec) {
                report.ok = false;
                report.failedRelPath = relPath.generic_wstring();
                report.failedDestPath = dstPath.wstring();
                report.failedErrorCode = static_cast<DWORD>(ec.value());
                report.failedErrorText = formatWin32Error(report.failedErrorCode);
                return false;
            }
        } else if (it->is_regular_file(ec)) {
            if (!copyFileRobust(entryPath, dstPath, relPath, staleDir, staleSeq, report)) {
                return false;
            }
        }
    }

    return true;
}

std::wstring normalizePath(const std::wstring& path) {
    std::wstring normalized = path;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), ::towlower);
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    while (!normalized.empty() && normalized.back() == L'\\') {
        normalized.pop_back();
    }
    return normalized;
}

std::wstring getAbsolutePath(const std::wstring& path) {
    if (path.empty()) return path;
    DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) return path;
    std::wstring buf(static_cast<size_t>(needed), L'\0');
    DWORD written = GetFullPathNameW(path.c_str(), needed, &buf[0], nullptr);
    if (written == 0 || written >= needed) return path;
    buf.resize(written);
    return buf;
}

bool isProcessRunningByPath(const std::wstring& exePath) {
    if (exePath.empty()) return false;

    const std::wstring normalizedExePath = normalizePath(getAbsolutePath(exePath));

    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnapshot == INVALID_HANDLE_VALUE) return false;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    BOOL hasProcess = Process32FirstW(hSnapshot, &pe);
    std::vector<wchar_t> processPath(4096, L'\0');

    while (hasProcess) {
        DWORD accessLevels[] = {
            PROCESS_QUERY_LIMITED_INFORMATION,
            PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
            PROCESS_QUERY_INFORMATION
        };

        bool inspected = false;
        for (DWORD access : accessLevels) {
            HANDLE hProcess = OpenProcess(access, FALSE, pe.th32ProcessID);
            if (!hProcess) continue;

            DWORD size = static_cast<DWORD>(processPath.size());
            if (QueryFullProcessImageNameW(hProcess, 0, processPath.data(), &size)) {
                std::wstring candidate(processPath.data(), size);
                if (normalizePath(candidate) == normalizedExePath) {
                    CloseHandle(hProcess);
                    CloseHandle(hSnapshot);
                    return true;
                }
                inspected = true;
            } else if (access == (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ)) {
                HMODULE hMod = nullptr;
                DWORD cbNeeded = 0;
                if (EnumProcessModules(hProcess, &hMod, sizeof(hMod), &cbNeeded)) {
                    DWORD modLen = GetModuleFileNameExW(hProcess, hMod, processPath.data(), static_cast<DWORD>(processPath.size()));
                    if (modLen > 0) {
                        std::wstring candidate(processPath.data(), modLen);
                        if (normalizePath(candidate) == normalizedExePath) {
                            CloseHandle(hProcess);
                            CloseHandle(hSnapshot);
                            return true;
                        }
                        inspected = true;
                    }
                }
            }

            CloseHandle(hProcess);
            if (inspected) break;
        }

        hasProcess = Process32NextW(hSnapshot, &pe);
    }

    CloseHandle(hSnapshot);
    return false;
}

bool waitForProcessExitByPath(const std::wstring& exePath, int timeoutMs) {
    if (exePath.empty()) return true;
    if (!isProcessRunningByPath(exePath)) return true;

    int waited = 0;
    constexpr int interval = 200;
    while (isProcessRunningByPath(exePath)) {
        if (waited >= timeoutMs) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(interval));
        waited += interval;
    }
    return true;
}

std::wstring buildHotReplaceSummary(const std::vector<std::wstring>& files, bool useChinese, bool useJapanese) {
    if (files.empty()) return {};

    std::wostringstream list;
    const size_t limit = std::min<size_t>(files.size(), 5);
    for (size_t i = 0; i < limit; ++i) {
        if (i > 0) list << L", ";
        list << files[i];
    }
    if (files.size() > limit) {
        list << L" (+" << (files.size() - limit) << L")";
    }

    if (useChinese) {
        return L"\n\n提示：以下正在运行的组件已通过更名替换完成更新，重启／重载对应客户端后生效：\n" + list.str();
    }
    if (useJapanese) {
        return L"\n\n注意：以下の実行中コンポーネントはリネーム置換で更新されました。該当クライアントを再起動／再読み込みすると有効になります：\n" + list.str();
    }
    return L"\n\nNote: The following running component(s) were updated via rename-replace and will take effect after restarting/reloading their host client:\n" + list.str();
}

std::wstring buildCopyFailureMessage(const CopyReport& report, bool useChinese, bool useJapanese) {
    std::wostringstream oss;
    if (useChinese) {
        oss << L"复制文件到目标路径失败！";
        if (!report.failedRelPath.empty()) {
            oss << L"\n\n失败文件：" << report.failedRelPath;
        }
        if (report.failedErrorCode != 0) {
            oss << L"\n错误代码：" << report.failedErrorCode;
            if (!report.failedErrorText.empty()) {
                oss << L"（" << report.failedErrorText << L"）";
            }
        }
        oss << L"\n\n若该文件正被其他程序（如 AI 客户端托管的 qkeymapper_mcp.exe）占用，请关闭对应程序后重试或手动解压覆盖。";
        oss << L"\n详情已记录至：update_files\\" << kErrorLogName;
    } else if (useJapanese) {
        oss << L"ファイルのコピー先パスへのコピーに失敗しました！";
        if (!report.failedRelPath.empty()) {
            oss << L"\n\n対象ファイル：" << report.failedRelPath;
        }
        if (report.failedErrorCode != 0) {
            oss << L"\nエラーコード：" << report.failedErrorCode;
            if (!report.failedErrorText.empty()) {
                oss << L"（" << report.failedErrorText << L"）";
            }
        }
        oss << L"\n\n他のプログラム（AIクライアントが起動した qkeymapper_mcp.exe など）が使用中の場合は、終了して再試行するか手動で展開して上書きしてください。";
        oss << L"\n詳細は update_files\\" << kErrorLogName << L" に記録されました。";
    } else {
        oss << L"Failed to copy files to the target path.";
        if (!report.failedRelPath.empty()) {
            oss << L"\n\nFailed file: " << report.failedRelPath;
        }
        if (report.failedErrorCode != 0) {
            oss << L"\nError code: " << report.failedErrorCode;
            if (!report.failedErrorText.empty()) {
                oss << L" (" << report.failedErrorText << L")";
            }
        }
        oss << L"\n\nIf this file is in use by another program (such as qkeymapper_mcp.exe hosted by an AI client), close it and retry or extract manually.";
        oss << L"\nDetails logged to: update_files\\" << kErrorLogName;
    }
    return oss.str();
}

} // namespace

int main() {
    SetProcessDPIAware();

    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) {
        MessageBoxW(nullptr, L"Failed to parse command line arguments.", L"ZipUpdater", MB_ICONERROR);
        return 1;
    }

    std::vector<std::wstring> args;
    args.reserve(static_cast<size_t>(wargc));
    for (int i = 0; i < wargc; ++i) {
        args.emplace_back(wargv[i]);
    }
    LocalFree(wargv);

    std::vector<wchar_t> selfPathBuf(4096, L'\0');
    DWORD selfLen = GetModuleFileNameW(nullptr, selfPathBuf.data(), static_cast<DWORD>(selfPathBuf.size()));
    const fs::path exeDir = (selfLen > 0)
        ? fs::path(std::wstring(selfPathBuf.data(), selfLen)).parent_path()
        : fs::current_path();
    SetCurrentDirectoryW(exeDir.c_str());

    if (args.size() < 4 || args.size() > 6) {
        showMessage(exeDir,
                    L"Usage: zipupdater.exe <zip_path> <copyfrom_path> <copyto_path> [executable_path] [--chinese|--japanese]",
                    MB_ICONWARNING);
        return 1;
    }

    const fs::path zipFilePath = fs::path(args[1]);
    const std::wstring copyFromRel = args[2];
    const fs::path copyToPath = fs::path(args[3]);
    std::wstring executablePathW;
    bool useChinese = false;
    bool useJapanese = false;

    if (args.size() == 5) {
        if (args[4] == L"--chinese") {
            useChinese = true;
        } else if (args[4] == L"--japanese") {
            useJapanese = true;
        } else {
            executablePathW = args[4];
        }
    } else if (args.size() == 6) {
        executablePathW = args[4];
        useChinese = (args[5] == L"--chinese");
        useJapanese = (args[5] == L"--japanese");
    }

    const fs::path staleDir = exeDir / kStaleDirName;

    if (!executablePathW.empty()) {
        if (!waitForProcessExitByPath(executablePathW, kMainExitWaitMs)) {
            showMessage(exeDir,
                        useChinese ? L"等待 QKeyMapper.exe 退出超时，无法完成文件复制！"
                        : useJapanese ? L"QKeyMapper.exe の終了待ちタイムアウト、ファイルをコピーできません！"
                        : L"Timeout waiting for QKeyMapper.exe to exit, cannot copy files!",
                        MB_ICONERROR);
            return 1;
        }

        // Briefly wait for the companion out-of-process crash reporter to finish exiting.
        const fs::path crashReporterPath = fs::path(executablePathW).parent_path() / kCrashReporterExeName;
        (void)waitForProcessExitByPath(crashReporterPath.wstring(), kCrashReporterExitWaitMs);
    }

    std::error_code existsEc;
    if (!fs::exists(zipFilePath, existsEc)) {
        showMessage(exeDir,
                    useChinese ? L"ZIP 文件不存在！"
                    : useJapanese ? L"ZIPファイルが存在しません！"
                    : L"The ZIP file does not exist!",
                    MB_ICONWARNING);
        return 1;
    }

    // Best-effort cleanup of stale .old files left from previous upgrades.
    cleanupStaleArtifacts(staleDir, copyToPath);

    const fs::path tempDir = exeDir / kTempDirName;
    try {
        removeDirectoryForce(tempDir);
        fs::create_directory(tempDir);
    } catch (const std::exception&) {
        showMessage(exeDir,
                    useChinese ? L"创建临时目录时发生错误！"
                    : useJapanese ? L"一時ディレクトリの作成中にエラーが発生しました！"
                    : L"An error occurred while creating the temporary directory!",
                    MB_ICONERROR);
        return 1;
    }

    const fs::path copyFromPath = tempDir / fs::path(copyFromRel);

    if (!extractZip(zipFilePath, tempDir)) {
        removeDirectoryForce(tempDir);
        showMessage(exeDir,
                    useChinese ? L"解压 ZIP 文件时发生错误！"
                    : useJapanese ? L"ZIPファイルの解凍中にエラーが発生しました！"
                    : L"An error occurred while extracting the ZIP file!",
                    MB_ICONERROR);
        return 1;
    }

    CopyReport copyReport;
    if (!copyDirectoryRobust(copyFromPath, copyToPath, staleDir, copyReport)) {
        writeErrorLog(exeDir, L"copyDirectoryRobust", copyReport);
        removeDirectoryForce(tempDir);
        showMessage(exeDir, buildCopyFailureMessage(copyReport, useChinese, useJapanese), MB_ICONERROR);
        return 1;
    }

    // Clean up temporary extraction directory and any stale files that became unlocked.
    removeDirectoryForce(tempDir);
    if (fs::exists(tempDir, existsEc)) {
        showMessage(exeDir,
                    useChinese ? L"删除临时目录时发生错误！"
                    : useJapanese ? L"一時ディレクトリの削除中にエラーが発生しました！"
                    : L"An error occurred while deleting the temporary directory!",
                    MB_ICONERROR);
    }
    cleanupStaleArtifacts(staleDir, copyToPath);

    // Restart target executable if provided.
    if (!executablePathW.empty()) {
        const fs::path restartPath(executablePathW);
        if (!fs::exists(restartPath, existsEc)) {
            showMessage(exeDir,
                        useChinese ? L"指定的可执行文件不存在！"
                        : useJapanese ? L"指定された実行可能ファイルが存在しません！"
                        : L"The executable file does not exist!",
                        MB_ICONWARNING);
            return 1;
        }

        std::wstring cmdLine = L"\"" + restartPath.wstring() + L"\"";
        const std::wstring workDir = restartPath.parent_path().wstring();
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(restartPath.c_str(),
                            &cmdLine[0],
                            nullptr,
                            nullptr,
                            FALSE,
                            DETACHED_PROCESS,
                            nullptr,
                            workDir.empty() ? nullptr : workDir.c_str(),
                            &si,
                            &pi)) {
            showMessage(exeDir,
                        useChinese ? L"运行可执行文件时发生错误！"
                        : useJapanese ? L"実行可能ファイルの実行中にエラーが発生しました！"
                        : L"An error occurred while running the executable!",
                        MB_ICONERROR);
        } else {
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
    }

    std::wstring successMsg = useChinese ? L"ZIP 文件解压并复制成功！"
        : useJapanese ? L"ZIPファイルが正常に解凍およびコピーされました！"
        : L"The ZIP file has been extracted and copied successfully!";
    successMsg += buildHotReplaceSummary(copyReport.hotReplacedFiles, useChinese, useJapanese);

    showMessage(exeDir, successMsg, MB_ICONINFORMATION);
    return 0;
}
