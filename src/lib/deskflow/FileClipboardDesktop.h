/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#pragma once

#include <QObject>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

class QTemporaryDir;
class QFile;

namespace deskflow {

// The native clipboard and paste shortcut are owned by the Qt main thread.
class FileClipboardDesktop : public QObject
{
public:
  struct Snapshot
  {
    QStringList paths;
    uint64_t generation = 0;
  };
  using StillFocused = std::function<bool()>;
  using Request = std::function<void()>;

  explicit FileClipboardDesktop(QObject *parent);
  ~FileClipboardDesktop() override;
  static FileClipboardDesktop *instance();
  static bool openSourceFile(QFile &file);
#if defined(Q_OS_WIN)
  static int writeWindowsClipboardPaths();
#endif

  Snapshot snapshot() const;
  void offer(uint64_t session, Request request);
  void clearOffer(uint64_t session);
  void progress(uint64_t session, qint64 received, qint64 total) const;
  void deliver(uint64_t session, QStringList files, std::shared_ptr<QTemporaryDir> directory);
  void fail(uint64_t session);
  bool beginPaste(StillFocused stillFocused);
  bool hasOffer() const;
  bool supported() const
  {
    return m_supported;
  }

private:
  void updateClipboard();
  static uint64_t clipboardSequence();
  static std::optional<QStringList> readFiles();
  static bool publishFiles(const QStringList &paths);
  bool installShortcut();
  void replayPaste();

  mutable std::mutex m_snapshotMutex;
  Snapshot m_snapshot;
  QStringList m_publishedFiles;
  std::shared_ptr<QTemporaryDir> m_publishedDirectory;
  std::vector<std::shared_ptr<QTemporaryDir>> m_pasteDirectories;
  uint64_t m_clipboardSequence = 0;
  uint64_t m_session = 0;
  uint64_t m_offerGeneration = 0;
  Request m_request;
  StillFocused m_stillFocused;
  bool m_supported = false;
  bool m_hasClipboardSequence = false;
};

} // namespace deskflow
