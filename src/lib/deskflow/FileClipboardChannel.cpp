/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#include "deskflow/FileClipboardChannel.h"

#include "base/Event.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "deskflow/FileClipboardDesktop.h"
#include "deskflow/ProtocolUtil.h"
#include "io/StreamFilter.h"
#include "net/SecureSocket.h"

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QUuid>

#include <algorithm>
#include <atomic>

namespace deskflow {
namespace {
constexpr int maxFiles = 64;
constexpr qint64 chunkSize = 128 * 1024;
// Leave room for keyboard, mouse and heartbeat traffic in the shared stream.
constexpr int blocksInFlight = 6;
constexpr qint64 receiveWindow = blocksInFlight * chunkSize;
constexpr qint64 maxTransferSize = 1024LL * 1024 * 1024;
constexpr int offerSize = 16;
std::atomic<uint64_t> s_nextSession = 0;

bool safeName(const QString &name)
{
  static const QRegularExpression invalid(QStringLiteral("[\\\\/:*?\"<>|\\x00-\\x1f]"));
  static const QRegularExpression reserved(
      QStringLiteral("^(CON|PRN|AUX|NUL|COM[0-9¹²³]|LPT[0-9¹²³])(?:\\.|$)"), QRegularExpression::CaseInsensitiveOption
  );
  return !name.isEmpty() && name != QStringLiteral(".") && name != QStringLiteral("..") &&
         name.toUtf8().size() <= 240 && !name.endsWith(u'.') && !name.endsWith(u' ') &&
         !invalid.match(name).hasMatch() && !reserved.match(name).hasMatch();
}

class PasteRequest final : public EventData
{
public:
  QByteArray offer;
};
} // namespace

FileClipboardChannel::FileClipboardChannel(IStream *stream, IEventQueue *events, bool serverSide)
    : m_stream(stream),
      m_events(events),
      m_session(std::make_shared<uint64_t>(++s_nextSession))
{
  auto *filter = dynamic_cast<StreamFilter *>(stream);
  auto *socket = filter ? dynamic_cast<SecureSocket *>(filter->getStream()) : nullptr;
  auto *desktop = FileClipboardDesktop::instance();
  m_supported = socket && socket->isSecureReady() &&
                (!serverSide || socket->securityLevel() == SecurityLevel::PeerAuth) && desktop && desktop->supported();
  if (!m_supported) {
    return;
  }
  m_events->addHandler(EventTypes::FileClipboardPaste, m_session.get(), [this](const Event &event) {
    const auto &request = *static_cast<PasteRequest *>(event.getDataObject());
    if (m_receiving && !m_requested && m_remoteOffer == request.offer) {
      m_requested = true;
      LOG_DEBUG("file clipboard paste requested");
      armTimeout();
      send(Message::Request, m_remoteOffer);
    }
  });
}

FileClipboardChannel::~FileClipboardChannel()
{
  resetIncoming();
  setReceiving(false);
  if (m_supported) {
    m_events->removeHandler(EventTypes::FileClipboardPaste, m_session.get());
  }
}

bool FileClipboardChannel::supported() const
{
  return m_supported && m_peerReady;
}

void FileClipboardChannel::announce()
{
  send(Message::Ready);
}

void FileClipboardChannel::setReceiving(bool enabled)
{
  m_receiving = enabled;
  if (!enabled && m_supported) {
    if (m_requested) {
      send(Message::Cancel, m_remoteOffer);
    }
    resetIncoming();
    m_remoteOffer.clear();
    auto *desktop = FileClipboardDesktop::instance();
    QMetaObject::invokeMethod(desktop, [desktop, id = *m_session] { desktop->clearOffer(id); }, Qt::QueuedConnection);
  }
}

void FileClipboardChannel::send(Message message, const QByteArray &payload)
{
  if (m_supported) {
    const std::string data(payload.constData(), payload.size());
    ProtocolUtil::writef(m_stream, kFileClipboardMessage, static_cast<uint32_t>(message), &data);
  }
}

void FileClipboardChannel::setLimitBytes(uint64_t bytes)
{
  const auto limit = static_cast<qint64>(std::min<uint64_t>(bytes, maxTransferSize));
  if (limit != m_limit) {
    setReceiving(false);
    resetOutgoing();
    m_limit = limit;
  }
}

bool FileClipboardChannel::sendOffer()
{
  if (!supported() || m_limit == 0) {
    return false;
  }
  resetOutgoing();
  const auto snapshot = FileClipboardDesktop::instance()->snapshot();
  m_localGeneration = snapshot.generation;
  m_localOffer =
      !snapshot.paths.isEmpty() && snapshot.paths.size() <= maxFiles ? QUuid::createUuid().toRfc4122() : QByteArray{};
  send(Message::Offer, m_localOffer);
  if (!m_localOffer.isEmpty()) {
    LOG_DEBUG("file clipboard offer sent (0 file bytes)");
  }
  return !m_localOffer.isEmpty();
}

void FileClipboardChannel::receiveOffer(const QByteArray &offer)
{
  if (!m_receiving || (!offer.isEmpty() && offer.size() != offerSize)) {
    return;
  }
  resetIncoming();
  m_remoteOffer = offer;
  auto *desktop = FileClipboardDesktop::instance();
  QMetaObject::invokeMethod(
      desktop,
      [desktop, session = m_session, eventQueue = m_events, offer] {
        if (offer.isEmpty()) {
          desktop->clearOffer(*session);
          return;
        }
        desktop->offer(*session, [weak = std::weak_ptr<uint64_t>(session), eventQueue, offer] {
          if (auto target = weak.lock()) {
            auto *event = new PasteRequest;
            event->offer = offer;
            eventQueue->addEvent(Event(EventTypes::FileClipboardPaste, target.get(), event));
          }
        });
      },
      Qt::QueuedConnection
  );
}

void FileClipboardChannel::sendManifest(const QByteArray &offer)
{
  const auto snapshot = FileClipboardDesktop::instance()->snapshot();
  if (m_localOffer.isEmpty() || offer != m_localOffer || snapshot.generation != m_localGeneration) {
    send(Message::Fail, offer);
    return;
  }
  if (!m_sourceFiles.empty()) {
    return;
  }
  QSet<QString> names;
  qint64 total = 0;
  QJsonArray manifest;
  for (const auto &path : snapshot.paths) {
    const QFileInfo info(path);
    const auto name = info.fileName();
    const auto normalized = name.normalized(QString::NormalizationForm_C).toCaseFolded();
    auto handle = std::make_unique<QFile>(path);
    if (!safeName(name) || names.contains(normalized) || info.isSymLink() || !info.isFile() ||
        !FileClipboardDesktop::openSourceFile(*handle)) {
      failOutgoing();
      return;
    }
    const auto size = handle->size();
    if (size < 0 || size > m_limit - total || info.size() != size) {
      failOutgoing();
      return;
    }
    names.insert(normalized);
    manifest.append(QJsonObject{{QStringLiteral("name"), name}, {QStringLiteral("size"), size}});
    m_sourceFiles.push_back({std::move(handle), info.lastModified(), size});
    total += size;
  }
  send(Message::Manifest, QJsonDocument(manifest).toJson(QJsonDocument::Compact));
  advanceSource();
}

void FileClipboardChannel::receiveManifest(const QByteArray &manifest)
{
  if (!m_requested || m_receiveDir || manifest.size() > 64 * 1024) {
    return;
  }
  const auto entries = QJsonDocument::fromJson(manifest).array();
  if (entries.isEmpty() || entries.size() > maxFiles) {
    failIncoming();
    return;
  }
  QSet<QString> names;
  qint64 total = 0;
  for (const QJsonValue &entry : entries) {
    const auto object = entry.toObject();
    const auto name = object.value(QStringLiteral("name")).toString();
    const auto size = object.value(QStringLiteral("size")).toInteger(-1);
    const auto normalized = name.normalized(QString::NormalizationForm_C).toCaseFolded();
    if (!safeName(name) || names.contains(normalized) || size < 0 || size > m_limit - total) {
      failIncoming();
      return;
    }
    names.insert(normalized);
    m_receiveFiles.append({name, size});
    total += size;
  }
  m_receiveDir = std::make_shared<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/deskflow-paste-XXXXXX"));
  if (!m_receiveDir->isValid()) {
    failIncoming();
    return;
  }
  const QStorageInfo disk(m_receiveDir->path());
  if (disk.isValid() && disk.bytesAvailable() < total) {
    failIncoming();
    return;
  }
  m_totalBytes = total;
  LOG_DEBUG("file clipboard receiving with up to %d blocks in flight", blocksInFlight);
  reportProgress();
  requestBlocks();
}

void FileClipboardChannel::sendBlock(const QByteArray &request)
{
  if (request.size() != sizeof(quint32) + sizeof(qint64)) {
    failOutgoing();
    return;
  }
  quint32 index = 0;
  qint64 offset = 0;
  QDataStream reader(request);
  reader >> index >> offset;
  if (m_sourceFiles.empty() || index != m_sourceIndex ||
      FileClipboardDesktop::instance()->snapshot().generation != m_localGeneration) {
    failOutgoing();
    return;
  }
  auto &[handle, lastModified, size] = m_sourceFiles[index];
  auto &file = *handle;
  const QFileInfo info(file);
  if (offset != file.pos() || offset >= size || info.isSymLink() || !info.isFile() || info.size() != size ||
      info.lastModified() != lastModified) {
    failOutgoing();
    return;
  }
  const auto count = std::min(chunkSize, size - offset);
  const auto data = file.read(count);
  if (data.size() != count) {
    failOutgoing();
    return;
  }
  if (offset == 0) {
    LOG_DEBUG("file clipboard sending file %u (%lld bytes)", index + 1, static_cast<long long>(size));
  }
  send(Message::Block, data);
  advanceSource();
}

void FileClipboardChannel::advanceSource()
{
  while (m_sourceIndex < m_sourceFiles.size()) {
    auto &file = m_sourceFiles[m_sourceIndex];
    if (file.handle->pos() < file.size) {
      return;
    }
    file.handle.reset();
    ++m_sourceIndex;
  }
  resetOutgoing();
}

void FileClipboardChannel::resetOutgoing()
{
  m_localOffer.clear();
  m_sourceIndex = 0;
  m_sourceFiles.clear();
}

void FileClipboardChannel::failOutgoing()
{
  send(Message::Fail, m_localOffer);
  resetOutgoing();
}

void FileClipboardChannel::receiveBlock(const QByteArray &block)
{
  if (!m_output) {
    return;
  }
  const auto &file = m_receiveFiles[m_savedPaths.size()];
  const auto expected = std::min(chunkSize, file.size - m_offset);
  if (expected <= 0 || expected > m_requestedOffset - m_offset || block.size() != expected ||
      m_output->write(block) != expected) {
    failIncoming();
    return;
  }
  m_offset += block.size();
  m_receivedBytes += block.size();
  if (m_progressTimer.elapsed() >= 250) {
    reportProgress();
  }
  requestBlocks();
}

void FileClipboardChannel::reportProgress()
{
  auto *desktop = FileClipboardDesktop::instance();
  QMetaObject::invokeMethod(
      desktop,
      [desktop, id = *m_session, received = m_receivedBytes, total = m_totalBytes] {
        desktop->progress(id, received, total);
      },
      Qt::QueuedConnection
  );
  m_progressTimer.start();
}

void FileClipboardChannel::requestBlocks()
{
  while (m_savedPaths.size() < m_receiveFiles.size()) {
    const auto &file = m_receiveFiles[m_savedPaths.size()];
    const auto path = m_receiveDir->filePath(file.name);
    if (!m_output) {
      m_output = std::make_unique<QSaveFile>(path);
      if (!m_output->open(QIODevice::WriteOnly)) {
        failIncoming();
        return;
      }
    }
    if (m_offset < file.size) {
      armTimeout();
      // TCP keeps the replies in request order, so files are still written sequentially.
      while (m_requestedOffset < file.size && m_requestedOffset - m_offset < receiveWindow) {
        QByteArray request;
        QDataStream writer(&request, QIODevice::WriteOnly);
        writer << static_cast<quint32>(m_savedPaths.size()) << m_requestedOffset;
        m_requestedOffset += std::min(chunkSize, file.size - m_requestedOffset);
        send(Message::Pull, request);
      }
      return;
    }
    if (!m_output->commit()) {
      failIncoming();
      return;
    }
    m_savedPaths.append(path);
    m_output.reset();
    m_offset = 0;
    m_requestedOffset = 0;
  }
  auto *desktop = FileClipboardDesktop::instance();
  LOG_DEBUG("file clipboard transfer staged %lld file(s)", static_cast<long long>(m_savedPaths.size()));
  QMetaObject::invokeMethod(
      desktop,
      [desktop, id = *m_session, paths = m_savedPaths, dir = m_receiveDir] { desktop->deliver(id, paths, dir); },
      Qt::QueuedConnection
  );
  resetIncoming();
}

void FileClipboardChannel::resetIncoming()
{
  if (m_timeout) {
    m_events->removeHandler(EventTypes::Timer, m_timeout);
    m_events->deleteTimer(m_timeout);
    m_timeout = nullptr;
  }
  m_requested = false;
  m_output.reset();
  m_receiveDir.reset();
  m_receiveFiles.clear();
  m_savedPaths.clear();
  m_offset = 0;
  m_requestedOffset = 0;
  m_receivedBytes = 0;
  m_totalBytes = 0;
}

void FileClipboardChannel::armTimeout()
{
  if (m_timeout) {
    m_events->removeHandler(EventTypes::Timer, m_timeout);
    m_events->deleteTimer(m_timeout);
  }
  m_timeout = m_events->newOneShotTimer(30, nullptr);
  m_events->addHandler(EventTypes::Timer, m_timeout, [this](const Event &) { failIncoming(); });
}

void FileClipboardChannel::failIncoming(bool notifySource)
{
  if (notifySource) {
    send(Message::Cancel, m_remoteOffer);
  }
  resetIncoming();
  auto *desktop = FileClipboardDesktop::instance();
  QMetaObject::invokeMethod(desktop, [desktop, id = *m_session] { desktop->fail(id); }, Qt::QueuedConnection);
}

bool FileClipboardChannel::readMessage()
{
  uint8_t command = 0;
  std::string data;
  if (!ProtocolUtil::readf(m_stream, kFileClipboardMessage + 4, &command, &data)) {
    return false;
  }
  if (command == static_cast<uint8_t>(Message::Ready)) {
    if (data.empty()) {
      m_peerReady = true;
    }
    return true;
  }
  if (!supported()) {
    return true;
  }
  const QByteArray payload(data.data(), data.size());
  switch (static_cast<Message>(command)) {
  case Message::Ready:
    break;
  case Message::Offer:
    receiveOffer(payload);
    break;
  case Message::Request:
    sendManifest(payload);
    break;
  case Message::Manifest:
    receiveManifest(payload);
    break;
  case Message::Pull:
    sendBlock(payload);
    break;
  case Message::Block:
    receiveBlock(payload);
    break;
  case Message::Fail:
    if (m_requested && payload == m_remoteOffer) {
      failIncoming(false);
    }
    break;
  case Message::Cancel:
    if (payload == m_localOffer) {
      resetOutgoing();
    }
    break;
  }
  return true;
}

} // namespace deskflow
