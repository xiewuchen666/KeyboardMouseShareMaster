/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#include "deskflow/FileClipboardDesktop.h"

#include "base/Log.h"
#include "deskflow/ipc/CoreIpc.h"

#include <QClipboard>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <utility>

namespace deskflow {
namespace {
FileClipboardDesktop *s_desktop = nullptr;

void sendPasteStatus(const QString &status)
{
  ipcSendToClient(QStringLiteral("fileClipboardProgress"), status);
}
} // namespace

FileClipboardDesktop::FileClipboardDesktop(QObject *parent) : QObject(parent)
{
  s_desktop = this;
  connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, &FileClipboardDesktop::updateClipboard);
  m_supported = installShortcut();
  if (m_supported) {
    updateClipboard();
    // Cocoa's Qt clipboard notification may only arrive when the app becomes active.
    auto *timer = new QTimer(this);
    timer->setInterval(100);
    connect(timer, &QTimer::timeout, this, &FileClipboardDesktop::updateClipboard);
    timer->start();
  }
}

FileClipboardDesktop::~FileClipboardDesktop()
{
  s_desktop = nullptr;
}

FileClipboardDesktop *FileClipboardDesktop::instance()
{
  return s_desktop;
}

FileClipboardDesktop::Snapshot FileClipboardDesktop::snapshot() const
{
  const std::lock_guard lock(m_snapshotMutex);
  return m_snapshot;
}

void FileClipboardDesktop::updateClipboard()
{
  const auto sequence = clipboardSequence();
  if (m_hasClipboardSequence && sequence == m_clipboardSequence) {
    return;
  }
  auto paths = readFiles();
  if (!paths) {
    // A delayed read must not leave an earlier clipboard file eligible for transfer.
    const std::lock_guard lock(m_snapshotMutex);
    if (!m_snapshot.paths.isEmpty()) {
      m_snapshot.paths.clear();
      ++m_snapshot.generation;
    }
    return;
  }
  m_hasClipboardSequence = true;
  m_clipboardSequence = sequence;
  if (*paths == m_publishedFiles) {
    paths->clear();
  } else {
    m_publishedFiles.clear();
    m_publishedDirectory.reset();
  }
  if (m_request || m_stillFocused) {
    clearOffer(m_session);
  }
  const std::lock_guard lock(m_snapshotMutex);
  m_snapshot = {std::move(*paths), m_snapshot.generation + 1};
}

void FileClipboardDesktop::offer(uint64_t session, Request request)
{
  updateClipboard();
  clearOffer(m_session);
  m_session = session;
  m_offerGeneration = snapshot().generation;
  m_request = std::move(request);
}

void FileClipboardDesktop::clearOffer(uint64_t session)
{
  if (m_session == session) {
    m_request = {};
    if (std::exchange(m_stillFocused, {})) {
      sendPasteStatus(QStringLiteral("cancelled"));
    }
  }
}

void FileClipboardDesktop::progress(uint64_t session, qint64 received, qint64 total) const
{
  if (session == m_session && m_stillFocused) {
    sendPasteStatus(QStringLiteral("%1 %2").arg(received).arg(total));
  }
}

bool FileClipboardDesktop::hasOffer() const
{
  return static_cast<bool>(m_request);
}

bool FileClipboardDesktop::beginPaste(StillFocused stillFocused)
{
  updateClipboard();
  if (!m_request || !stillFocused || snapshot().generation != m_offerGeneration) {
    return false;
  }
  m_stillFocused = std::move(stillFocused);
  auto request = std::exchange(m_request, {});
  sendPasteStatus(QStringLiteral("waiting"));
  request();
  return true;
}

void FileClipboardDesktop::deliver(uint64_t session, QStringList paths, std::shared_ptr<QTemporaryDir> directory)
{
  updateClipboard();
  if (session != m_session || !m_stillFocused || snapshot().generation != m_offerGeneration) {
    return;
  }
  auto stillFocused = std::exchange(m_stillFocused, {});
  if (!stillFocused()) {
    sendPasteStatus(QStringLiteral("targetChanged"));
    return;
  }
  const auto previousFiles = m_publishedFiles;
  const auto previousDirectory = m_publishedDirectory;
  m_publishedFiles = std::move(paths);
  m_publishedDirectory = directory;
  if (!publishFiles(m_publishedFiles)) {
    m_publishedFiles = previousFiles;
    m_publishedDirectory = previousDirectory;
    sendPasteStatus(QStringLiteral("failed"));
    LOG_WARN("file clipboard could not publish received files");
    return;
  }
  m_pasteDirectories.push_back(directory);
  // The shell may copy asynchronously. Retain the staged files after publishing.
  QTimer::singleShot(std::chrono::minutes(15), this, [this, directory] { std::erase(m_pasteDirectories, directory); });
  if (stillFocused()) {
    replayPaste();
    sendPasteStatus(QStringLiteral("handedOff"));
    LOG_DEBUG("file clipboard native paste dispatched");
  } else {
    sendPasteStatus(QStringLiteral("targetChanged"));
  }
}

void FileClipboardDesktop::fail(uint64_t session)
{
  if (session == m_session && std::exchange(m_stillFocused, {})) {
    sendPasteStatus(QStringLiteral("failed"));
  }
  LOG_WARN("file clipboard transfer did not complete");
}

#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
bool FileClipboardDesktop::installShortcut()
{
  return false;
}
void FileClipboardDesktop::replayPaste()
{
}
uint64_t FileClipboardDesktop::clipboardSequence()
{
  return 0;
}
std::optional<QStringList> FileClipboardDesktop::readFiles()
{
  return QStringList{};
}
bool FileClipboardDesktop::publishFiles(const QStringList &)
{
  return false;
}
#endif

#if !defined(Q_OS_WIN)
bool FileClipboardDesktop::openSourceFile(QFile &file)
{
  return file.open(QIODevice::ReadOnly);
}
#endif

} // namespace deskflow
