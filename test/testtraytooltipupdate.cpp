/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include "traytooltipupdate.h"

#include <QStringList>
#include <QtTest>

using namespace OCC;

class TestTrayToolTipUpdate : public QObject
{
    Q_OBJECT

private:
    struct RecordingTray {
        const QString &toolTip() const
        {
            return text;
        }

        void setToolTip(const QString &newText)
        {
            text = newText;
            writes.append(newText);
        }

        QString text;
        QStringList writes;
    };

private Q_SLOTS:
    void forwardsChangedTextAndClearsButNotRepeatedText()
    {
        auto tray = RecordingTray();
        const auto first = QStringLiteral("First");
        const auto second = QStringLiteral("Second");
        const auto empty = QString();

        updateTrayToolTipIfChanged(tray, first);
        updateTrayToolTipIfChanged(tray, first);
        updateTrayToolTipIfChanged(tray, second);
        updateTrayToolTipIfChanged(tray, empty);
        updateTrayToolTipIfChanged(tray, empty);
        updateTrayToolTipIfChanged(tray, first);

        const auto expectedWrites = QStringList{first, second, empty, first};
        QCOMPARE(tray.writes, expectedWrites);
    }
};

QTEST_APPLESS_MAIN(TestTrayToolTipUpdate)
#include "testtraytooltipupdate.moc"
