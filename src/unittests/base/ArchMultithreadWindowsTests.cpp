/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "arch/Arch.h"
#include "arch/ArchException.h"

#include <QTest>

class ArchMultithreadWindowsTests : public QObject
{
  Q_OBJECT

private Q_SLOTS:
  void handlesPendingCancellation()
  {
    Arch arch;
    arch.init();

    arch.testCancelThread();
    const auto thread = arch.newCurrentThread();
    arch.cancelThread(thread);
    arch.closeThread(thread);

    QVERIFY_THROWS_EXCEPTION(ThreadCancelException, arch.testCancelThread());
    arch.testCancelThread();
  }
};

QTEST_GUILESS_MAIN(ArchMultithreadWindowsTests)
#include "ArchMultithreadWindowsTests.moc"
