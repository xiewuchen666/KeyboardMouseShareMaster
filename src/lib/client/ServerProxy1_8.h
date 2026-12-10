/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "client/ServerProxy1_7.h"
#include "deskflow/FileClipboardChannel.h"
#include "deskflow/KeyboardLayoutManager.h"

#include <string>
#include <string_view>

//! Proxy for server implementing protocol version 1.8
class ServerProxy1_8 : public ServerProxy1_7
{
public:
  ServerProxy1_8(Client *client, deskflow::IStream *stream, IEventQueue *events, bool fileClipboard = false);
  ~ServerProxy1_8() override = default;
  deskflow::FileClipboardChannel *fileClipboard() override
  {
    return m_fileClipboard.get();
  }

protected:
  ConnectionResult parseHandshakeMessage(const uint8_t *code) override;
  ConnectionResult parseMessage(const uint8_t *code) override;

private:
  void setServerLayouts();
  void setActiveServerLayout(const std::string_view &layout);

  std::string m_serverLayout;
  bool m_isUserNotifiedAboutLayoutSyncError = false;
  deskflow::KeyboardLayoutManager m_layoutManager;
  std::unique_ptr<deskflow::FileClipboardChannel> m_fileClipboard;
};
