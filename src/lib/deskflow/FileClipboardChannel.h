/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <vector>

class IEventQueue;
class EventQueueTimer;
class QFile;
class QSaveFile;
class QTemporaryDir;

namespace deskflow {
class IStream;

// Per negotiated, encrypted connection. Offers contain only an opaque ID.
class FileClipboardChannel
{
public:
  FileClipboardChannel(IStream *stream, IEventQueue *events, bool serverSide);
  ~FileClipboardChannel();
  FileClipboardChannel(const FileClipboardChannel &) = delete;
  FileClipboardChannel &operator=(const FileClipboardChannel &) = delete;

  bool supported() const;
  void announce();
  void setReceiving(bool enabled);
  bool sendOffer();
  void setLimitBytes(uint64_t bytes);
  bool readMessage();

private:
  enum class Message : uint8_t
  {
    Ready,
    Offer,
    Request,
    Manifest,
    Pull,
    Block,
    Fail,
    Cancel
  };
  struct File
  {
    QString name;
    qint64 size;
  };
  struct SourceFile
  {
    std::unique_ptr<QFile> handle;
    QDateTime lastModified;
    qint64 size;
  };

  void send(Message message, const QByteArray &payload = {});
  void receiveOffer(const QByteArray &offer);
  void sendManifest(const QByteArray &offer);
  void receiveManifest(const QByteArray &manifest);
  void sendBlock(const QByteArray &request);
  void advanceSource();
  void resetOutgoing();
  void failOutgoing();
  void receiveBlock(const QByteArray &block);
  void requestBlocks();
  void reportProgress();
  void resetIncoming();
  void failIncoming(bool notifySource = true);
  void armTimeout();

  IStream *m_stream;
  IEventQueue *m_events;
  std::shared_ptr<uint64_t> m_session;
  bool m_supported = false;
  bool m_peerReady = false;
  bool m_receiving = false;
  qint64 m_limit = 0;
  QByteArray m_localOffer;
  uint64_t m_localGeneration = 0;
  std::vector<SourceFile> m_sourceFiles;
  size_t m_sourceIndex = 0;
  QByteArray m_remoteOffer;
  bool m_requested = false;
  std::shared_ptr<QTemporaryDir> m_receiveDir;
  QList<File> m_receiveFiles;
  QStringList m_savedPaths;
  std::unique_ptr<QSaveFile> m_output;
  qint64 m_offset = 0;
  qint64 m_requestedOffset = 0;
  qint64 m_receivedBytes = 0;
  qint64 m_totalBytes = 0;
  QElapsedTimer m_progressTimer;
  EventQueueTimer *m_timeout = nullptr;
};

inline constexpr char kFileClipboardMessage[] = "DFCP%1i%s";
} // namespace deskflow
