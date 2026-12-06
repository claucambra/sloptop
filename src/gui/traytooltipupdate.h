/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <QString>

namespace OCC
{

template<typename Tray>
void updateTrayToolTipIfChanged(Tray &tray, const QString &text)
{
    if (tray.toolTip() != text) {
        tray.setToolTip(text);
    }
}

} // namespace OCC
