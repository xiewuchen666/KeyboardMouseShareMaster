/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2015 - 2021 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "deskflow/FileClipboardChannel.h"
#include "server/ClientProxy1_7.h"

class ClientProxy1_8 : public ClientProxy1_7
{
public:
  ClientProxy1_8(
      const std::string &name, deskflow::IStream *adoptedStream, Server *server, IEventQueue *events,
      bool fileClipboard = false
  );
  ~ClientProxy1_8() override = default;

  void keyDown(KeyID, KeyModifierMask, KeyButton, const std::string &) override;
  void keyRepeat(KeyID, KeyModifierMask, int32_t count, KeyButton, const std::string &) override;
  deskflow::FileClipboardChannel *fileClipboard() override
  {
    return m_fileClipboard.get();
  }

protected:
  bool parseMessage(const uint8_t *code) override;

private:
  void synchronizeLanguages() const;
  std::unique_ptr<deskflow::FileClipboardChannel> m_fileClipboard;
};
