/*
 * SPDX-FileCopyrightText: 2018 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "folderstatusview.h"
#include "folderstatusdelegate.h"

#include <QHeaderView>
#include <QKeyEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSizePolicy>
#include <QtGlobal>

namespace OCC {

FolderStatusView::FolderStatusView(QWidget *parent) : QTreeView(parent)
{
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    connect(this, &QAbstractItemView::clicked, this, [this](const QModelIndex &index) {
        // indexAt() already checks the clicked viewport position.
        if (index.data(FolderStatusDelegate::AddButton).toBool() && index.flags().testFlag(Qt::ItemIsEnabled)) {
            Q_EMIT addFolderActivated();
        }
    });
}

QSize FolderStatusView::sizeHint() const
{
    auto hint = QTreeView::sizeHint();
    hint.setHeight(visibleRowsHeight() + (header()->isVisible() ? header()->height() : 0) + 2 * frameWidth());
    return hint;
}

QSize FolderStatusView::minimumSizeHint() const
{
    return sizeHint();
}

QModelIndex FolderStatusView::indexAt(const QPoint &point) const
{
    QModelIndex index = QTreeView::indexAt(point);
    if (index.data(FolderStatusDelegate::AddButton).toBool() && !visualRect(index).contains(point)) {
        return {};
    }
    return index;
}

QRect FolderStatusView::visualRect(const QModelIndex &index) const
{
    QRect rect = QTreeView::visualRect(index);
    if (index.data(FolderStatusDelegate::AddButton).toBool()) {
        rect.setLeft(viewport()->rect().left());
        rect.setWidth(viewport()->width());
        return FolderStatusDelegate::addButtonRect(rect, layoutDirection());
    }
    return rect;
}

void FolderStatusView::keyPressEvent(QKeyEvent *event)
{
    const auto index = currentIndex();
    const auto key = event->key();
    const auto isActivationKey = key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Space;
    auto modifiers = event->modifiers();
    modifiers.setFlag(Qt::KeypadModifier, false);
    if (isActivationKey && modifiers == Qt::NoModifier && index.data(FolderStatusDelegate::AddButton).toBool()) {
        event->accept();
        if (!event->isAutoRepeat() && index.flags().testFlag(Qt::ItemIsEnabled)) {
            Q_EMIT addFolderActivated();
        }
        return;
    }

    QTreeView::keyPressEvent(event);
}

void FolderStatusView::keyboardSearch(const QString &search)
{
    const auto previous = currentIndex();
    QTreeView::keyboardSearch(search);

    const auto current = currentIndex();
    if (!current.isValid() || current == previous) {
        return;
    }

    const auto row = visualRect(current);
    if (!row.isValid()) {
        return;
    }

    // This tree fits its rows; the settings page scrolls in an outer viewport.
    for (auto ancestor = parentWidget(); ancestor; ancestor = ancestor->parentWidget()) {
        const auto scrollArea = qobject_cast<QScrollArea *>(ancestor);
        if (!scrollArea || !scrollArea->widget() || !scrollArea->widget()->isAncestorOf(this)) {
            continue;
        }

        const auto scrollViewport = scrollArea->viewport();
        const auto top = viewport()->mapTo(scrollViewport, row.topLeft()).y();
        const auto bottom = top + row.height();
        const auto bar = scrollArea->verticalScrollBar();
        if (top < 0) {
            bar->setValue(bar->value() + top);
        } else if (bottom > scrollViewport->height()) {
            bar->setValue(bar->value() + bottom - scrollViewport->height());
        }
        break;
    }
}

int FolderStatusView::visibleRowsHeight(const QModelIndex &parent) const
{
    auto height = 0;
    const auto rows = model() ? model()->rowCount(parent) : 0;
    for (auto row = 0; row < rows; ++row) {
        const auto index = model()->index(row, 0, parent);
        height += rowHeight(index);
        if (isExpanded(index)) {
            height += visibleRowsHeight(index);
        }
    }
    return height;
}

} // namespace OCC
