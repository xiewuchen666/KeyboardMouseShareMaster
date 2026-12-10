/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#include "deskflow/FileClipboardDesktop.h"

#include "base/Log.h"

#include <QAbstractNativeEventFilter>
#include <QByteArray>
#include <QClipboard>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMimeData>
#include <QScopeGuard>
#include <QTimer>
#include <QUrl>

#include <Aclapi.h>
#include <ExDisp.h>
#include <Ole2.h>
#include <Shellapi.h>
#include <Windows.h>
#include <Wtsapi32.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <vector>

namespace deskflow {
namespace {
constexpr int pasteId = 0x4b53;
constexpr unsigned int maxFiles = 64;
constexpr auto maxReply = 9 * 1024 * 1024;
constexpr auto replyHeader = "DF-FILES-1\n";
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

QStringList dropPaths(HDROP drop)
{
  const auto count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
  if (count > maxFiles) {
    return {};
  }
  QStringList paths;
  for (UINT i = 0; i < count; ++i) {
    const auto length = DragQueryFileW(drop, i, nullptr, 0);
    std::vector<wchar_t> name(length + 1);
    if (length == 0 || DragQueryFileW(drop, i, name.data(), length + 1) != length) {
      return {};
    }
    const auto path = QDir::fromNativeSeparators(QString::fromWCharArray(name.data(), length));
    if (!QDir::isAbsolutePath(path) || path.startsWith(QStringLiteral("//"))) {
      return {};
    }
    paths.append(path);
  }
  return paths;
}

std::optional<QStringList> readNativeDrop()
{
  if (!OpenClipboard(nullptr)) {
    return std::nullopt;
  }
  const auto close = qScopeGuard([] { CloseClipboard(); });
  const auto drop = reinterpret_cast<HDROP>(GetClipboardData(CF_HDROP));
  return drop ? std::optional<QStringList>{dropPaths(drop)} : std::nullopt;
}

std::optional<QStringList> readOleDrop()
{
  IDataObject *data = nullptr;
  if (FAILED(OleGetClipboard(&data)) || !data) {
    return std::nullopt;
  }
  const auto release = qScopeGuard([data] { data->Release(); });
  FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
  STGMEDIUM medium{};
  if (FAILED(data->GetData(&format, &medium))) {
    return std::nullopt;
  }
  const auto releaseMedium = qScopeGuard([&medium] { ReleaseStgMedium(&medium); });
  return medium.tymed == TYMED_HGLOBAL && medium.hGlobal
             ? std::optional<QStringList>{dropPaths(reinterpret_cast<HDROP>(medium.hGlobal))}
             : std::nullopt;
}

bool isSystemProcess()
{
  static const bool system = [] {
    HANDLE handle = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &handle)) {
      return false;
    }
    const Handle token(handle, &CloseHandle);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    std::vector<BYTE> data(size);
    return GetTokenInformation(token.get(), TokenUser, data.data(), size, &size) &&
           IsWellKnownSid(reinterpret_cast<const TOKEN_USER *>(data.data())->User.Sid, WinLocalSystemSid);
  }();
  return system;
}

Handle sessionUserToken()
{
  DWORD session = 0;
  HANDLE handle = nullptr;
  if (ProcessIdToSessionId(GetCurrentProcessId(), &session) && session != 0) {
    WTSQueryUserToken(session, &handle);
  }
  return {handle, &CloseHandle};
}

QStringList queryInteractiveClipboard()
{
  const auto token = sessionUserToken();
  if (!token) {
    return {};
  }

  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE readHandle = nullptr, writeHandle = nullptr;
  if (!CreatePipe(&readHandle, &writeHandle, &security, 0)) {
    return {};
  }
  const Handle output(readHandle, &CloseHandle);
  Handle childOutput(writeHandle, &CloseHandle);
  if (!SetHandleInformation(output.get(), HANDLE_FLAG_INHERIT, 0)) {
    return {};
  }
  const Handle nullDevice(
      CreateFileW(
          L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr
      ),
      &CloseHandle
  );
  if (nullDevice.get() == INVALID_HANDLE_VALUE) {
    return {};
  }

  SIZE_T attributeSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
  std::vector<BYTE> attributeBuffer(attributeSize);
  auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
  if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize)) {
    return {};
  }
  const auto freeAttributes = qScopeGuard([attributes] { DeleteProcThreadAttributeList(attributes); });
  HANDLE inheritedHandles[] = {childOutput.get(), nullDevice.get()};
  if (!UpdateProcThreadAttribute(
          attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritedHandles, sizeof(inheritedHandles), nullptr, nullptr
      )) {
    return {};
  }

  std::wstring executable(32768, L'\0');
  const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
  if (length == 0 || length >= executable.size()) {
    return {};
  }
  executable.resize(length);
  auto commandLine = L"\"" + executable + L"\" --clipboard-file-paths";
  wchar_t desktop[] = L"winsta0\\default";
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.lpDesktop = desktop;
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = startup.StartupInfo.hStdError = nullDevice.get();
  startup.StartupInfo.hStdOutput = childOutput.get();
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION child{};
  if (!CreateProcessAsUserW(
          token.get(), executable.c_str(), commandLine.data(), nullptr, nullptr, TRUE,
          CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &child
      )) {
    return {};
  }
  const Handle process(child.hProcess, &CloseHandle);
  const Handle thread(child.hThread, &CloseHandle);
  childOutput.reset();
  const auto stopReader = qScopeGuard([&process] {
    if (WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT) {
      TerminateProcess(process.get(), 1);
    }
  });

  QByteArray response;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    DWORD available = 0;
    if (!PeekNamedPipe(output.get(), nullptr, 0, nullptr, &available, nullptr)) {
      if (GetLastError() != ERROR_BROKEN_PIPE) {
        return {};
      }
      break;
    }
    if (available == 0) {
      if (WaitForSingleObject(process.get(), 15) == WAIT_OBJECT_0 &&
          (!PeekNamedPipe(output.get(), nullptr, 0, nullptr, &available, nullptr) || available == 0)) {
        break;
      }
      continue;
    }
    char bytes[8192];
    DWORD count = 0;
    if (!ReadFile(output.get(), bytes, std::min<DWORD>(available, sizeof(bytes)), &count, nullptr) ||
        response.size() + count > maxReply) {
      return {};
    }
    response.append(bytes, count);
  }
  DWORD exitCode = 1;
  if (!GetExitCodeProcess(process.get(), &exitCode) || exitCode != 0 || !response.startsWith(replyHeader)) {
    return {};
  }
  const auto paths =
      QString::fromUtf8(response.sliced(std::char_traits<char>::length(replyHeader))).split(u'\n', Qt::SkipEmptyParts);
  if (paths.size() > maxFiles || std::ranges::any_of(paths, [](const QString &path) {
        return !QDir::isAbsolutePath(path) || path.startsWith(QStringLiteral("//"));
      })) {
    return {};
  }
  return paths;
}

std::optional<QStringList> readSignedInClipboard()
{
  static std::future<QStringList> worker;
  static DWORD pendingSequence = 0;
  const auto sequence = GetClipboardSequenceNumber();
  if (worker.valid()) {
    if (worker.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
      return std::nullopt;
    }
    auto paths = worker.get();
    if (pendingSequence == sequence) {
      if (!paths.isEmpty()) {
        LOG_DEBUG(
            "file clipboard read %lld local path(s) in the interactive user session",
            static_cast<long long>(paths.size())
        );
      }
      return paths;
    }
  }
  pendingSequence = sequence;
  worker = std::async(std::launch::async, queryInteractiveClipboard);
  return std::nullopt;
}

void sendPasteKeys()
{
  INPUT events[4]{};
  for (auto &event : events) {
    event.type = INPUT_KEYBOARD;
  }
  events[0].ki.wVk = events[3].ki.wVk = VK_CONTROL;
  events[1].ki.wVk = events[2].ki.wVk = 'V';
  events[2].ki.dwFlags = events[3].ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput(4, events, sizeof(INPUT));
}

bool explorerFilePane(HWND window)
{
  wchar_t name[64]{};
  if (!window || !GetClassNameW(window, name, 64) || wcscmp(name, L"CabinetWClass") != 0) {
    return false;
  }
  GUITHREADINFO info{};
  info.cbSize = sizeof(info);
  const auto thread = GetWindowThreadProcessId(window, nullptr);
  if (GetGUIThreadInfo(thread, &info) && info.hwndFocus && GetClassNameW(info.hwndFocus, name, 64)) {
    return _wcsicmp(name, L"Edit") != 0 && _wcsnicmp(name, L"RichEdit", 8) != 0;
  }
  return false;
}

bool grantReadAccess(const QString &path, PSID user, DWORD permissions)
{
  auto nativePath = QDir::toNativeSeparators(path).toStdWString();
  PACL currentAcl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  auto status = GetNamedSecurityInfoW(
      nativePath.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &currentAcl, nullptr, &descriptor
  );
  const std::unique_ptr<void, decltype(&LocalFree)> savedDescriptor(descriptor, &LocalFree);
  if (status != ERROR_SUCCESS || !currentAcl) {
    return status == ERROR_SUCCESS;
  }

  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions = permissions;
  access.grfAccessMode = GRANT_ACCESS;
  BuildTrusteeWithSidW(&access.Trustee, user);
  PACL updatedAcl = nullptr;
  status = SetEntriesInAclW(1, &access, currentAcl, &updatedAcl);
  const std::unique_ptr<void, decltype(&LocalFree)> updatedAccess(updatedAcl, &LocalFree);
  if (status == ERROR_SUCCESS) {
    status = SetNamedSecurityInfoW(
        nativePath.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, updatedAcl, nullptr
    );
  }
  if (status != ERROR_SUCCESS) {
    LOG_WARN("file clipboard could not grant Explorer access to staged data (Windows error %lu)", status);
  }
  return status == ERROR_SUCCESS;
}

bool allowExplorerToRead(const QStringList &paths)
{
  const auto window = GetForegroundWindow();
  DWORD processId = 0;
  if (paths.isEmpty() || !explorerFilePane(window) || !GetWindowThreadProcessId(window, &processId)) {
    return false;
  }
  const std::unique_ptr<void, decltype(&CloseHandle)> process(
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId), &CloseHandle
  );
  HANDLE tokenHandle = nullptr;
  if (!process || !OpenProcessToken(process.get(), TOKEN_QUERY, &tokenHandle)) {
    return false;
  }
  const std::unique_ptr<void, decltype(&CloseHandle)> token(tokenHandle, &CloseHandle);
  DWORD size = 0;
  GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
  if (size == 0) {
    return false;
  }
  std::vector<BYTE> buffer(size);
  if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) {
    return false;
  }

  // The service may run as LocalSystem while Explorer uses the signed-in user's token.
  const auto user = reinterpret_cast<const TOKEN_USER *>(buffer.data())->User.Sid;
  if (!grantReadAccess(QFileInfo(paths.front()).absolutePath(), user, FILE_GENERIC_READ | FILE_TRAVERSE)) {
    return false;
  }
  for (const auto &path : paths) {
    if (!grantReadAccess(path, user, FILE_GENERIC_READ)) {
      return false;
    }
  }
  return true;
}

// Resolve the active Explorer folder through the shell rather than a localized window title.
QString folder(HWND window)
{
  if (!explorerFilePane(window)) {
    return {};
  }
  IShellWindows *windows = nullptr;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&windows)))) {
    return {};
  }
  QString result;
  long count = 0;
  windows->get_Count(&count);
  for (long i = 0; i < count; ++i) {
    VARIANT index;
    VariantInit(&index);
    index.vt = VT_I4;
    index.lVal = i;
    IDispatch *item = nullptr;
    if (FAILED(windows->Item(index, &item)) || !item) {
      continue;
    }
    IWebBrowserApp *browser = nullptr;
    if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&browser)))) {
      SHANDLE_PTR hwnd = 0;
      BSTR url = nullptr;
      if (SUCCEEDED(browser->get_HWND(&hwnd)) && reinterpret_cast<HWND>(hwnd) == window &&
          SUCCEEDED(browser->get_LocationURL(&url)) && url) {
        const auto path = QString::fromWCharArray(url, SysStringLen(url));
        if (path.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) {
          if (!result.isEmpty() && result != path) {
            result.clear();
            SysFreeString(url);
            browser->Release();
            item->Release();
            break;
          }
          result = path;
        }
      }
      SysFreeString(url);
      browser->Release();
    }
    item->Release();
  }
  windows->Release();
  return result;
}

class Shortcut final : public QObject, public QAbstractNativeEventFilter
{
public:
  explicit Shortcut(FileClipboardDesktop *desktop) : QObject(desktop), m_desktop(desktop)
  {
    QCoreApplication::instance()->installNativeEventFilter(this);
    auto *timer = new QTimer(this);
    timer->setInterval(75);
    connect(timer, &QTimer::timeout, this, [this] {
      // Poll the inexpensive window class; resolve the folder only when the user pastes.
      const auto front = GetForegroundWindow();
      if (m_desktop->hasOffer() && explorerFilePane(front)) {
        if (!m_armed) {
          m_armed = RegisterHotKey(nullptr, pasteId, MOD_CONTROL | MOD_NOREPEAT, 'V');
        }
      } else {
        disarm();
      }
    });
    timer->start();
  }

  ~Shortcut() override
  {
    disarm();
    QCoreApplication::instance()->removeNativeEventFilter(this);
  }

  bool nativeEventFilter(const QByteArray &, void *message, qintptr *) override
  {
    auto *msg = static_cast<MSG *>(message);
    if (msg->message != WM_HOTKEY || msg->wParam != pasteId) {
      return false;
    }
    disarm();
    const auto window = GetForegroundWindow();
    const auto path = folder(window);
    if (path.isEmpty() ||
        !m_desktop->beginPaste([window, path] { return GetForegroundWindow() == window && folder(window) == path; })) {
      // A local action superseded the offer after the shortcut was registered.
      // Give the normal Explorer paste action back to the foreground app.
      sendPasteKeys();
    }
    return true;
  }

private:
  void disarm()
  {
    if (m_armed) {
      UnregisterHotKey(nullptr, pasteId);
      m_armed = false;
    }
  }

  FileClipboardDesktop *m_desktop;
  bool m_armed = false;
};
} // namespace

bool FileClipboardDesktop::installShortcut()
{
  new Shortcut(this);
  return true;
}

uint64_t FileClipboardDesktop::clipboardSequence()
{
  return GetClipboardSequenceNumber();
}

std::optional<QStringList> FileClipboardDesktop::readFiles()
{
  const bool nativeFormat = IsClipboardFormatAvailable(CF_HDROP);
  if (nativeFormat) {
    if (auto paths = readNativeDrop()) {
      LOG_DEBUG("file clipboard read %lld local path(s) using CF_HDROP", static_cast<long long>(paths->size()));
      return paths;
    }
  }
  if (isSystemProcess()) {
    return readSignedInClipboard();
  }
  if (auto paths = readOleDrop()) {
    LOG_DEBUG("file clipboard read %lld local path(s) using OLE", static_cast<long long>(paths->size()));
    return paths;
  }
  // Explorer can delay rendering CF_HDROP. Retry instead of caching an empty list.
  return nativeFormat ? std::nullopt : std::optional<QStringList>{QStringList{}};
}

int FileClipboardDesktop::writeWindowsClipboardPaths()
{
  const auto ole = OleInitialize(nullptr);
  const auto uninitialize = qScopeGuard([ole] {
    if (SUCCEEDED(ole)) {
      OleUninitialize();
    }
  });
  auto paths = readNativeDrop();
  if (!paths && SUCCEEDED(ole)) {
    paths = readOleDrop();
  }
  const auto result = QByteArray(replyHeader) + paths.value_or(QStringList{}).join(u'\n').toUtf8();
  DWORD count = 0;
  return WriteFile(
             GetStdHandle(STD_OUTPUT_HANDLE), result.constData(), static_cast<DWORD>(result.size()), &count, nullptr
         ) && count == static_cast<DWORD>(result.size())
             ? 0
             : 1;
}

bool FileClipboardDesktop::openSourceFile(QFile &file)
{
  if (!isSystemProcess()) {
    return file.open(QIODevice::ReadOnly);
  }
  const auto token = sessionUserToken();
  if (!token || !ImpersonateLoggedOnUser(token.get())) {
    return false;
  }
  const auto restoreUser = qScopeGuard([] {
    if (!RevertToSelf()) {
      qFatal("file clipboard could not restore the Windows thread identity");
    }
  });
  return file.open(QIODevice::ReadOnly);
}

bool FileClipboardDesktop::publishFiles(const QStringList &paths)
{
  if (!allowExplorerToRead(paths)) {
    return false;
  }
  QList<QUrl> urls;
  for (const auto &path : paths) {
    urls.append(QUrl::fromLocalFile(path));
  }
  auto *mime = new QMimeData;
  mime->setUrls(urls);
  auto *clipboard = QGuiApplication::clipboard();
  clipboard->setMimeData(mime);
  return clipboard->ownsClipboard();
}

void FileClipboardDesktop::replayPaste()
{
  sendPasteKeys();
}

} // namespace deskflow
