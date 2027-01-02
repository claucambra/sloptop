/*
 * SPDX-FileCopyrightText: 2025 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: CC0-1.0
 *
 * This software is in the public domain, furnished "as is", without technical
 * support, and with no warranty, express or implied, as to its usefulness for
 * any purpose.
 */

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPointer>
#include <QSignalSpy>
#include <QStandardItemModel>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextEdit>
#include <QTextLayout>
#include <QtTest>

#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QVBoxLayout>

#include "account.h"
#include "foldermantestutils.h"
#include "logger.h"
#include "syncenginetestutils.h"
#include "testhelper.h"
#include "theme.h"

#include "accountsettings.h"
#include "configfile.h"
#include "folderstatusdelegate.h"
#include "folderstatusview.h"
#ifdef Q_OS_LINUX
#include "folderwizard.h"
#endif
#include "ignorelisteditor.h"
#include "ignorelisttablewidget.h"

using namespace OCC;
using namespace Qt::StringLiterals;

class TestAccountSettings : public QObject
{
    Q_OBJECT

    FolderManTestHelper helper;

    static QVariantMap
    shortcutCapabilities(const bool userStatusEnabled, const bool assistantEnabled, const QString &assistantVersion = QStringLiteral("1.0.9"))
    {
        return {
            {QStringLiteral("user_status"), QVariantMap{{QStringLiteral("enabled"), userStatusEnabled}}},
            {QStringLiteral("assistant"),
             QVariantMap{
                 {QStringLiteral("enabled"), assistantEnabled},
                 {QStringLiteral("version"), assistantVersion},
             }},
        };
    }

    static QPushButton *shortcutButton(const AccountSettings &settings, const char *objectName)
    {
        return settings.findChild<QPushButton *>(QString::fromLatin1(objectName));
    }

    /** @brief Creates an account backed by the test network access manager. */
    static AccountPtr accountWithFakeNetworkAccessManager()
    {
        auto *const fakeNetworkAccessManager = new FakeQNAM({});
        fakeNetworkAccessManager->setOverride(
            [fakeNetworkAccessManager](QNetworkAccessManager::Operation operation, const QNetworkRequest &request, QIODevice *) {
                return new FakePayloadReply(operation,
                                            request,
                                            QByteArrayLiteral(R"({"ocs":{"meta":{"status":"ok","statuscode":200,"message":"OK"},"data":{}}})"),
                                            fakeNetworkAccessManager);
            });

        auto account = Account::create();
        account->setUrl(QUrl(QStringLiteral("https://example.invalid")));
        account->setCredentials(new FakeCredentials{fakeNetworkAccessManager});
        return account;
    }

    struct MnemonicRendering {
        QColor background;
        QColor strongestForeground;
    };

    /** @brief Returns a palette whose window and text-editor roles use the given colours in every group. */
    static QPalette paletteWithColors(const QColor &base, const QColor &text)
    {
        auto palette = QPalette{};
        const auto windowTextValue = qGray(text.rgb());
        const auto windowText = QColor::fromRgb(windowTextValue, windowTextValue, windowTextValue);
        for (const auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
            palette.setColor(group, QPalette::Window, base);
            palette.setColor(group, QPalette::Base, base);
            palette.setColor(group, QPalette::WindowText, windowText);
            palette.setColor(group, QPalette::Text, text);
        }
        return palette;
    }

    /** @brief Renders the text edit and returns its background and the pixel that differs most from it. */
    static MnemonicRendering renderMnemonic(QTextEdit *textEdit)
    {
        textEdit->setTextCursor(QTextCursor(textEdit->document()));
        const auto image = textEdit->viewport()->grab().toImage();
        auto rendering = MnemonicRendering{image.pixelColor(0, 0), {}};
        auto strongestDifference = -1;
        for (auto y = 0; y < image.height(); ++y) {
            for (auto x = 0; x < image.width(); ++x) {
                const auto pixel = image.pixelColor(x, y);
                const auto difference = qAbs(qGray(pixel.rgb()) - qGray(rendering.background.rgb()));
                if (difference > strongestDifference) {
                    strongestDifference = difference;
                    rendering.strongestForeground = pixel;
                }
            }
        }
        return rendering;
    }

private Q_SLOTS:
    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

    void test_whenAccountStateIsNotConnected_doesNotCrash()
    {
        auto account = Account::create();
        auto accountState = new FakeAccountState(account);
        accountState->setStateForTesting(OCC::AccountState::SignedOut);
        QCOMPARE_EQ(accountState->state(), OCC::AccountState::SignedOut);
        AccountSettings a(accountState);
    }

    void test_retiringEncryptionActionButtonsStayHidden()
    {
        using namespace Qt::StringLiterals;

        auto account = Account::create();
        auto accountState = FakeAccountState(account);
        accountState.setStateForTesting(AccountState::SignedOut);
        QCOMPARE_EQ(accountState.state(), AccountState::SignedOut);
        AccountSettings settings(&accountState);
        const auto panel = settings.findChild<QWidget *>(u"encryptionMessage"_s);
        const auto layout = settings.findChild<QLayout *>(u"encryptionMessageButtonsLayout"_s);
        QVERIFY(panel);
        QVERIFY(layout);

        QAction retained(u"Original label"_s, panel);
        panel->addAction(&retained);
        settings.updateEncryptionMessageActions();

        const QPointer<QPushButton> retired(panel->findChild<QPushButton *>());
        QVERIFY(retired);
        QVERIFY(!retired->isHidden());
        QCOMPARE(retired->text(), retained.text());

        QAction added(u"Another action"_s, panel);
        panel->addAction(&added);
        settings.updateEncryptionMessageActions();

        QVERIFY(retired);
        QVERIFY(retired->isHidden());
        QCOMPARE(layout->indexOf(retired.data()), -1);
        retained.setText(u"Updated label"_s);
        QVERIFY(retired->isHidden());
        QCOMPARE(retired->text(), u"Original label"_s);

        int replacements = 0;
        for (int i = 0; i < layout->count(); ++i) {
            const auto button = qobject_cast<QPushButton *>(layout->itemAt(i)->widget());
            if (button && button->text() == retained.text()) {
                QVERIFY(!button->isHidden());
                ++replacements;
            }
        }
        QCOMPARE(replacements, 1);
    }

    void test_whenAccountStateIsConnected_doesNotCrash()
    {
        // this occurred because ConnectionValidator used to set the account
        // inside a Account's _e2e member, instead of letting Account itself
        // do that.

        auto account = Account::create();
        auto accountState = new FakeAccountState(account);
        QCOMPARE_EQ(accountState->state(), OCC::AccountState::Connected);
        AccountSettings a(accountState);
    }

    void addFolderRowKeyboardActivation()
    {
        auto account = Account::create();
        FakeAccountState state(account);
        AccountSettings settings(&state);
        const auto view = settings.findChild<FolderStatusView *>(u"_folderList"_s);
        QVERIFY(view);

        // Assert that AccountSettings wires the signal, then isolate keyboard dispatch from the
        // modal folder picker and the workflow started by showing the account settings.
        QVERIFY(QObject::disconnect(view, &FolderStatusView::addFolderActivated, &settings, nullptr));
        QSignalSpy activation(view, &FolderStatusView::addFolderActivated);
        QVERIFY(activation.isValid());

        const auto model = view->model();
        QVERIFY(model);
        const auto addRow = model->index(model->rowCount() - 1, 0);
        QVERIFY(addRow.data(FolderStatusDelegate::AddButton).toBool());
        QVERIFY(addRow.flags().testFlag(Qt::ItemIsEnabled));
        QVERIFY(view->focusPolicy() & Qt::TabFocus);
        view->selectionModel()->setCurrentIndex(addRow, QItemSelectionModel::NoUpdate);
        QCOMPARE(view->currentIndex(), addRow);

        for (const auto key : {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space}) {
            QTest::keyClick(view, key);
            QCOMPARE(activation.count(), 1);
            QKeyEvent repeat(QEvent::KeyPress, key, Qt::NoModifier, QString(), true);
            QApplication::sendEvent(view, &repeat);
            QCOMPARE(activation.count(), 1);
            activation.clear();
        }

        state.setStateForTesting(AccountState::SignedOut);
        const auto disabledRow = model->index(model->rowCount() - 1, 0);
        QVERIFY(disabledRow.data(FolderStatusDelegate::AddButton).toBool());
        QVERIFY(!disabledRow.flags().testFlag(Qt::ItemIsEnabled));
        // Normal traversal skips disabled rows; force a current index to test the guard.
        view->selectionModel()->setCurrentIndex(disabledRow, QItemSelectionModel::NoUpdate);
        QCOMPARE(view->currentIndex(), disabledRow);
        QTest::keyClick(view, Qt::Key_Return);
        QTest::keyClick(view, Qt::Key_Enter);
        QTest::keyClick(view, Qt::Key_Space);
        QVERIFY(activation.isEmpty());
    }

#ifdef Q_OS_LINUX
    void addFolderCreationFailureRestoresExistingSyncScheduling()
    {
        QTemporaryDir configRoot;
        QTemporaryDir localRoot;
        QVERIFY(configRoot.isValid());
        QVERIFY(localRoot.isValid());
        const auto previousConfig = ConfigFile().configPath();
        QVERIFY(ConfigFile::setConfDir(configRoot.path()));
        const auto restoreConfig = qScopeGuard([&] { ConfigFile::setConfDir(previousConfig); });

        bool siblingStarted = false;
        const auto account = accountWithFakeNetworkAccessManager();
        // Folder keeps an owning AccountStatePtr, so the fake state must be heap-owned.
        const AccountStatePtr state(new FakeAccountState(account));
        AccountSettings settings(state.data());
        FolderWizard wizard(account, &settings);
        // Exercise the real accepted-signal handler without opening the native picker or loading remote listings.
        QVERIFY(QObject::connect(&wizard, SIGNAL(accepted()), &settings, SLOT(slotFolderWizardAccepted())));

        const auto manager = helper.fm;
        QVERIFY(manager->map().isEmpty());
        const auto restoreFolders = qScopeGuard([manager] {
            manager->unloadAndDeleteAllFolders();
            manager->setSyncEnabled(true);
        });
        manager->setSyncEnabled(false); // Same scheduler state as AccountSettings::slotAddFolder.
        const QDir root(localRoot.path());
        QVERIFY(root.mkdir(u"sibling"_s));
        auto definition = FolderDefinition{};
        definition.alias = u"Wizard scheduling sibling"_s;
        definition.localPath = FolderDefinition::prepareLocalPath(root.filePath(u"sibling"_s));
        definition.targetPath = u"/"_s;
        definition.virtualFilesMode = Vfs::Off;
        const auto sibling = manager->addFolder(state.data(), definition);
        QVERIFY(sibling);
        QVERIFY(sibling->canSync());
        manager->scheduleFolder(sibling);
        QVERIFY(manager->scheduleQueue().contains(sibling));
        const auto siblingAlias = sibling->alias();

        QVERIFY(root.mkdir(u"selected"_s));
        const auto selectedPath = root.filePath(u"selected"_s);
        wizard.setField(u"sourceFolder"_s, selectedPath);
        wizard.setProperty("targetPath", u"/Selected"_s);
        wizard.setProperty("useVirtualFiles", false);
        QCOMPARE(wizard.field(u"sourceFolder"_s).toString(), selectedPath);
        QVERIFY(root.rmdir(u"selected"_s));
        QFile replacement(selectedPath);
        QVERIFY(replacement.open(QIODevice::WriteOnly));
        QCOMPARE(replacement.write("file"), 4);
        replacement.close();

        connect(sibling, &Folder::syncStateChange, &settings, [&] {
            siblingStarted |= sibling->syncResult().status() == SyncResult::SyncPrepare;
        });

        QStringList warningTitles;
        QTimer dismissWarning;
        connect(&dismissWarning, &QTimer::timeout, &settings, [&] {
            for (const auto box : settings.findChildren<QMessageBox *>()) {
                if (box->isVisible()) {
                    warningTitles.append(box->windowTitle());
                    box->accept();
                }
            }
        });
        dismissWarning.start(1);
        Q_EMIT wizard.accepted();
        dismissWarning.stop();

        QCOMPARE(warningTitles, QStringList{AccountSettings::tr("Folder creation failed")});
        QVERIFY(QFileInfo(selectedPath).isFile());
        QCOMPARE(manager->map().size(), 1);
        QCOMPARE(manager->map().value(siblingAlias), sibling);

        // If the modal loop did not dispatch the sibling, drive the scheduler once directly.
        if (!siblingStarted) {
            QVERIFY(QMetaObject::invokeMethod(manager, "slotStartScheduledFolderSync", Qt::DirectConnection));
        }
        QVERIFY2(siblingStarted, "A failed Add Folder wizard must not block existing queued syncs");
        QVERIFY(!manager->scheduleQueue().contains(sibling));
    }
#endif

    void addFolderRowPointerActivation()
    {
        QStandardItemModel model(2, 1);
        auto *addItem = new QStandardItem;
        addItem->setData(1, FolderStatusDelegate::AddButton);
        addItem->setSizeHint(QSize(640, 64));
        addItem->setEditable(false);
        model.setItem(0, 0, addItem);
        auto *ordinaryItem = new QStandardItem(u"Ordinary row"_s);
        ordinaryItem->setSizeHint(QSize(640, 64));
        ordinaryItem->setEditable(false);
        model.setItem(1, 0, ordinaryItem);

        // Exercise the view's semantic signal without a settings dialog, sync manager or wizard.
        FolderStatusView view;
        view.setAttribute(Qt::WA_DontShowOnScreen);
        view.setRootIsDecorated(false);
        view.setHeaderHidden(true);
        view.setModel(&model);
        view.resize(800, 180);
        view.show();
        view.doItemsLayout();

        const auto addIndex = model.index(0, 0);
        const auto ordinaryIndex = model.index(1, 0);
        const auto buttonRect = view.visualRect(addIndex);
        QVERIFY(buttonRect.isValid());
        const auto viewportRect = view.viewport()->rect();
        QVERIFY(viewportRect.contains(buttonRect));
        const auto inside = buttonRect.center();
        const auto outsideX = buttonRect.left() > viewportRect.left() ? viewportRect.left() : viewportRect.right();
        const auto outside = QPoint(outsideX, inside.y());
        QVERIFY(!buttonRect.contains(outside));
        QCOMPARE(view.indexAt(inside), addIndex);
        QVERIFY(!view.indexAt(outside).isValid());

        QSignalSpy activation(&view, &FolderStatusView::addFolderActivated);
        QSignalSpy clicked(&view, &QAbstractItemView::clicked);
        QVERIFY(activation.isValid());
        QVERIFY(clicked.isValid());

        const auto clickAt = [&view](const QPoint &point) {
            const auto globalPoint = view.viewport()->mapToGlobal(point);
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(point), QPointF(globalPoint),
                Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(view.viewport(), &press);
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(point), QPointF(globalPoint),
                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(view.viewport(), &release);
        };

        // Direct local events do not require moving the system mouse cursor.
        clickAt(inside);
        QCOMPARE(clicked.count(), 1);
        QCOMPARE(clicked.first().first().value<QModelIndex>(), addIndex);
        QCOMPARE(activation.count(), 1);
        clicked.clear();
        activation.clear();

        clickAt(outside);
        QVERIFY(clicked.isEmpty());
        QVERIFY(activation.isEmpty());

        const auto ordinaryPoint = view.visualRect(ordinaryIndex).center();
        QCOMPARE(view.indexAt(ordinaryPoint), ordinaryIndex);
        clickAt(ordinaryPoint);
        QCOMPARE(clicked.count(), 1);
        QCOMPARE(clicked.first().first().value<QModelIndex>(), ordinaryIndex);
        QVERIFY(activation.isEmpty());
        clicked.clear();

        addItem->setData(2, FolderStatusDelegate::AddButton);
        addItem->setEnabled(false);
        QVERIFY(!addIndex.flags().testFlag(Qt::ItemIsEnabled));
        QCOMPARE(view.indexAt(inside), addIndex);
        clickAt(inside);
        QVERIFY(activation.isEmpty());
    }

    void test_accountSectionsFollowExpectedOrder()
    {
        auto account = Account::create();
        auto accountState = FakeAccountState(account);
        AccountSettings settings(&accountState);

        const auto layout = settings.findChild<QVBoxLayout *>(QStringLiteral("verticalLayout_2"));
        const auto shortcutsPanel = settings.findChild<QWidget *>(QStringLiteral("accountShortcutsPanel"));
        const auto syncFoldersPanel = settings.findChild<QWidget *>(QStringLiteral("syncFoldersPanel"));
        const auto fileProviderPanel = settings.findChild<QWidget *>(QStringLiteral("fileProviderMaintenancePanel"));
        const auto encryptionPanel = settings.findChild<QWidget *>(QStringLiteral("encryptionPanel"));
        const auto connectionPanel = settings.findChild<QWidget *>(QStringLiteral("accountStatusPanel"));
        const auto accountActionsPanel = settings.findChild<QWidget *>(QStringLiteral("accountActionsPanel"));
        QVERIFY(layout);
        QVERIFY(shortcutsPanel);
        QVERIFY(syncFoldersPanel);
        QVERIFY(fileProviderPanel);
        QVERIFY(qobject_cast<QFrame *>(fileProviderPanel));
        QVERIFY(encryptionPanel);
        QVERIFY(connectionPanel);
        QVERIFY(accountActionsPanel);

        QVERIFY(layout->indexOf(shortcutsPanel) < layout->indexOf(syncFoldersPanel));
        QVERIFY(layout->indexOf(syncFoldersPanel) < layout->indexOf(fileProviderPanel));
        QVERIFY(layout->indexOf(fileProviderPanel) < layout->indexOf(encryptionPanel));
        QVERIFY(layout->indexOf(encryptionPanel) < layout->indexOf(connectionPanel));
        QVERIFY(layout->indexOf(connectionPanel) < layout->indexOf(accountActionsPanel));
        QCOMPARE(fileProviderPanel->layout()->contentsMargins(), shortcutsPanel->layout()->contentsMargins());
    }

    void test_accountShortcutsFollowConnectionState()
    {
        auto account = accountWithFakeNetworkAccessManager();
        account->setCapabilities(shortcutCapabilities(true, true));
        auto accountState = FakeAccountState(account);
        AccountSettings settings(&accountState);

        const auto activitiesButton = shortcutButton(settings, "activitiesShortcutButton");
        const auto userStatusButton = shortcutButton(settings, "userStatusShortcutButton");
        const auto assistantButton = shortcutButton(settings, "assistantShortcutButton");
        const auto searchButton = shortcutButton(settings, "searchShortcutButton");
        QVERIFY(activitiesButton);
        QVERIFY(userStatusButton);
        QVERIFY(assistantButton);
        QVERIFY(searchButton);
        QVERIFY(!activitiesButton->isHidden());
        QVERIFY(!userStatusButton->isHidden());
        QVERIFY(!assistantButton->isHidden());
        QVERIFY(!searchButton->isHidden());

        accountState.setStateForTesting(AccountState::SignedOut);
        QVERIFY(activitiesButton->isHidden());
        QVERIFY(userStatusButton->isHidden());
        QVERIFY(assistantButton->isHidden());
        QVERIFY(searchButton->isHidden());

        accountState.setStateForTesting(AccountState::Connected);
        QVERIFY(!activitiesButton->isHidden());
        QVERIFY(!userStatusButton->isHidden());
        QVERIFY(!assistantButton->isHidden());
        QVERIFY(!searchButton->isHidden());
    }

    void test_accountShortcutLabelsMatchDedicatedWindows()
    {
        auto account = Account::create();
        auto accountState = FakeAccountState(account);
        AccountSettings settings(&accountState);

        QCOMPARE(shortcutButton(settings, "activitiesShortcutButton")->text(), QCoreApplication::translate("ActivitiesWindow", "Activities"));
        QCOMPARE(shortcutButton(settings, "userStatusShortcutButton")->text(), QCoreApplication::translate("UserStatusWindow", "Online status"));
        QCOMPARE(shortcutButton(settings, "assistantShortcutButton")->text(), QCoreApplication::translate("AssistantWindow", "Assistant"));
        QCOMPARE(shortcutButton(settings, "searchShortcutButton")->text(), QCoreApplication::translate("SearchWindow", "Search"));
    }

    void test_assistantShortcutIconUsesLightPaletteForeground()
    {
        auto account = accountWithFakeNetworkAccessManager();
        account->setCapabilities(shortcutCapabilities(true, true));
        auto accountState = FakeAccountState(account);
        auto parent = QWidget{};
        auto lightPalette = parent.palette();
        lightPalette.setColor(QPalette::Base, Qt::white);
        parent.setPalette(lightPalette);
        AccountSettings settings(&accountState, &parent);

        const auto assistantButton = shortcutButton(settings, "assistantShortcutButton");
        QVERIFY(assistantButton);

        const auto iconImage = assistantButton->icon().pixmap(QSize(24, 24)).toImage();
        QVERIFY(!iconImage.isNull());
        auto foregroundPixel = QColor{};
        for (auto y = 0; y < iconImage.height(); ++y) {
            for (auto x = 0; x < iconImage.width(); ++x) {
                const auto pixel = iconImage.pixelColor(x, y);
                if (pixel.alpha() > foregroundPixel.alpha()) {
                    foregroundPixel = pixel;
                }
            }
        }
        QVERIFY(foregroundPixel.alpha() > 0);
        QVERIFY(Theme::isDarkColor(foregroundPixel));
    }

    void test_accountShortcutsFollowLiveCapabilities()
    {
        auto account = accountWithFakeNetworkAccessManager();
        auto accountState = FakeAccountState(account);
        AccountSettings settings(&accountState);

        const auto activitiesButton = shortcutButton(settings, "activitiesShortcutButton");
        const auto userStatusButton = shortcutButton(settings, "userStatusShortcutButton");
        const auto assistantButton = shortcutButton(settings, "assistantShortcutButton");
        const auto searchButton = shortcutButton(settings, "searchShortcutButton");
        QVERIFY(activitiesButton);
        QVERIFY(userStatusButton);
        QVERIFY(assistantButton);
        QVERIFY(searchButton);
        QVERIFY(!activitiesButton->isHidden());
        QVERIFY(userStatusButton->isHidden());
        QVERIFY(assistantButton->isHidden());
        QVERIFY(!searchButton->isHidden());

        account->setCapabilities(shortcutCapabilities(true, true, QStringLiteral("1.0.8")));
        QVERIFY(!userStatusButton->isHidden());
        QVERIFY(assistantButton->isHidden());

        account->setCapabilities(shortcutCapabilities(true, true));
        QVERIFY(!userStatusButton->isHidden());
        QVERIFY(!assistantButton->isHidden());

        account->setCapabilities(shortcutCapabilities(false, false));
        QVERIFY(userStatusButton->isHidden());
        QVERIFY(assistantButton->isHidden());
    }

    void test_accountShortcutButtonsEmitAccountSpecificRequests()
    {
        auto account = accountWithFakeNetworkAccessManager();
        account->setCapabilities(shortcutCapabilities(true, true));
        auto accountState = FakeAccountState(account);
        AccountSettings settings(&accountState);

        AccountState *activitiesAccount = nullptr;
        AccountState *userStatusAccount = nullptr;
        AccountState *assistantAccount = nullptr;
        AccountState *searchAccount = nullptr;
        connect(&settings, &AccountSettings::showIssuesList, this, [&activitiesAccount](AccountState *requestedAccount) {
            activitiesAccount = requestedAccount;
        });
        connect(&settings, &AccountSettings::showUserStatus, this, [&userStatusAccount](AccountState *requestedAccount) {
            userStatusAccount = requestedAccount;
        });
        connect(&settings, &AccountSettings::showAssistant, this, [&assistantAccount](AccountState *requestedAccount) {
            assistantAccount = requestedAccount;
        });
        connect(&settings, &AccountSettings::showSearch, this, [&searchAccount](AccountState *requestedAccount) {
            searchAccount = requestedAccount;
        });

        shortcutButton(settings, "activitiesShortcutButton")->click();
        shortcutButton(settings, "userStatusShortcutButton")->click();
        shortcutButton(settings, "assistantShortcutButton")->click();
        shortcutButton(settings, "searchShortcutButton")->click();

        QCOMPARE(activitiesAccount, &accountState);
        QCOMPARE(userStatusAccount, &accountState);
        QCOMPARE(assistantAccount, &accountState);
        QCOMPARE(searchAccount, &accountState);
    }

    void test_mnemonicDialog_wrapsLongMnemonic()
    {
        auto account = Account::create();
        auto accountState = new FakeAccountState(account);
        accountState->setStateForTesting(AccountState::SignedOut);
        AccountSettings accountSettings(accountState);

        const auto mnemonic = QStringLiteral(
            "squirrel purchase favorite document remember solution "
            "language discover umbrella tomorrow exercise mountain");

        auto dialogFound = false;
        auto textEditFound = false;
        auto readOnly = false;
        auto displayedMnemonic = QString{};
        auto lineWrapMode = QTextEdit::NoWrap;
        auto horizontalScrollBarPolicy = Qt::ScrollBarAsNeeded;
        auto initialDialogWidth = 0;
        auto resizedDialogWidth = 0;
        auto initialTextEditWidth = 0;
        auto resizedTextEditWidth = 0;
        auto visualLineCount = 0;

        QMetaObject::invokeMethod(this, [&] {
            const auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());

            if (!dialog) {
                QApplication::closeAllWindows();
                return;
            }

            dialogFound = true;
            initialDialogWidth = dialog->width();

            const auto mnemonicTextEdit = dialog->findChild<QTextEdit *>(QStringLiteral("mnemonicTextEdit"));

            if (mnemonicTextEdit) {
                textEditFound = true;
                initialTextEditWidth = mnemonicTextEdit->width();
            }

            dialog->resize(initialDialogWidth / 2, dialog->height());

            QMetaObject::invokeMethod(dialog, [&, dialog, mnemonicTextEdit] {
                resizedDialogWidth = dialog->width();

                if (mnemonicTextEdit) {
                    resizedTextEditWidth = mnemonicTextEdit->width();
                    readOnly = mnemonicTextEdit->isReadOnly();
                    displayedMnemonic = mnemonicTextEdit->toPlainText();
                    lineWrapMode = mnemonicTextEdit->lineWrapMode();
                    horizontalScrollBarPolicy = mnemonicTextEdit->horizontalScrollBarPolicy();

                    const auto textLayout = mnemonicTextEdit->document()->firstBlock().layout();

                    if (textLayout) {
                        visualLineCount = textLayout->lineCount();
                    }
                }

                dialog->accept();
            }, Qt::QueuedConnection);
        }, Qt::QueuedConnection);

        const auto invoked = QMetaObject::invokeMethod(&accountSettings, "displayMnemonic", Qt::DirectConnection, Q_ARG(QString, mnemonic));

        QVERIFY(invoked);
        QVERIFY(dialogFound);
        QVERIFY(textEditFound);
        QVERIFY(readOnly);
        QCOMPARE(displayedMnemonic, mnemonic);
        QCOMPARE(lineWrapMode, QTextEdit::WidgetWidth);
        QCOMPARE(horizontalScrollBarPolicy, Qt::ScrollBarAlwaysOff);
        QVERIFY(resizedDialogWidth < initialDialogWidth);
        QVERIFY(resizedTextEditWidth < initialTextEditWidth);
        QVERIFY(visualLineCount > 1);
    }

    void test_mnemonicDialog_followsPaletteAtRuntime()
    {
        using namespace Qt::StringLiterals;

        auto account = Account::create();
        auto accountState = new FakeAccountState(account);
        accountState->setStateForTesting(AccountState::SignedOut);
        AccountSettings accountSettings(accountState);

        const auto originalPalette = QApplication::palette();
        const auto darkPalette = paletteWithColors(QColor(0x1e1e1e), QColor(0x70f0f0));
        const auto lightPalette = paletteWithColors(QColor(0xffffff), QColor(0x701070));
        QApplication::setPalette(darkPalette);

        auto textEditFound = false;
        auto darkRendering = MnemonicRendering{};
        auto lightRendering = MnemonicRendering{};

        QMetaObject::invokeMethod(
            this,
            [&] {
                const auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                if (!dialog) {
                    QApplication::closeAllWindows();
                    return;
                }

                const auto mnemonicTextEdit = dialog->findChild<QTextEdit *>(u"mnemonicTextEdit"_s);
                if (mnemonicTextEdit) {
                    textEditFound = true;
                    darkRendering = renderMnemonic(mnemonicTextEdit);
                    QApplication::setPalette(lightPalette);
                    QCoreApplication::processEvents();
                    lightRendering = renderMnemonic(mnemonicTextEdit);
                }
                dialog->accept();
            },
            Qt::QueuedConnection);

        QMetaObject::invokeMethod(&accountSettings, "displayMnemonic", Qt::DirectConnection, Q_ARG(QString, u"squirrel purchase favorite document"_s));
        QApplication::setPalette(originalPalette);

        QVERIFY(textEditFound);
        // Glyph antialiasing blends the Text colour with the neutral background.
        constexpr auto hueToleranceDegrees = 15;
        QCOMPARE(darkRendering.background, darkPalette.color(QPalette::Base));
        QVERIFY(!Theme::isDarkColor(darkRendering.strongestForeground));
        QVERIFY(qAbs(darkRendering.strongestForeground.hsvHue() - darkPalette.color(QPalette::Text).hsvHue()) <= hueToleranceDegrees);
        QCOMPARE(lightRendering.background, lightPalette.color(QPalette::Base));
        QVERIFY(Theme::isDarkColor(lightRendering.strongestForeground));
        QVERIFY(qAbs(lightRendering.strongestForeground.hsvHue() - lightPalette.color(QPalette::Text).hsvHue()) <= hueToleranceDegrees);
    }

    void test_globalIgnoreList_hasScopeDescription()
    {
        IgnoreListEditor editor;

        const auto descriptionLabel = editor.findChild<QLabel *>(QStringLiteral("ignorePatternsDescription"));

        const auto controls = editor.findChild<QWidget *>(u"globalIgnoreSettingsPanelContents"_s);
        QVERIFY(controls && controls->isVisibleTo(&editor));
        const auto buttons = editor.findChild<QDialogButtonBox *>();
        QVERIFY(buttons && buttons->standardButtons().testFlag(QDialogButtonBox::RestoreDefaults));
        QVERIFY(descriptionLabel);
        QCOMPARE(descriptionLabel->text(), QStringLiteral("Global exclusion list for all accounts and synchronized folders"));
    }

    void test_specificIgnoreList_hasScopeDescription()
    {
        QTemporaryDir temporaryFolder(QDir(QDir::tempPath()).filePath(u"Folder & Name-XXXXXX"_s));
        QVERIFY(temporaryFolder.isValid());
        IgnoreListEditor editor(nullptr, temporaryFolder.path());
        const auto firstPanel = editor.findChild<QFrame *>(u"globalIgnoreSettingsPanel"_s);
        QVERIFY(firstPanel);
        const auto descriptionLabel = firstPanel->findChild<QLabel *>(u"ignorePatternsDescription"_s);
        QVERIFY(descriptionLabel && descriptionLabel->isVisibleTo(&editor));
        QVERIFY(descriptionLabel->text().contains(QFileInfo(temporaryFolder.path()).fileName().toHtmlEscaped()));
        const auto controls = firstPanel->findChild<QWidget *>(u"globalIgnoreSettingsPanelContents"_s);
        QVERIFY(controls && controls->isHidden());
        const auto buttons = editor.findChild<QDialogButtonBox *>();
        QVERIFY(buttons);
        QCOMPARE(buttons->standardButtons(), QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        const auto patternsPanel = editor.findChild<QFrame *>(u"ignoredPatternsPanel"_s);
        QVERIFY(patternsPanel && patternsPanel->findChild<IgnoreListTableWidget *>());
        QVERIFY(descriptionLabel->text().contains(u"href=\"global-ignore-list\""_s));

        QCOMPARE(descriptionLabel->textFormat(), Qt::RichText);
        QVERIFY(descriptionLabel->wordWrap());
        QVERIFY(!descriptionLabel->openExternalLinks());
    }

    void test_folderIgnoreList_displaysNativeRootPath()
    {
        const auto root = QDir::rootPath();
        IgnoreListEditor editor(nullptr, root);
        const auto description = editor.findChild<QLabel *>(u"ignorePatternsDescription"_s);
        QVERIFY(description);
        const auto text = QTextDocumentFragment::fromHtml(description->text()).toPlainText();
        QVERIFY(text.contains(QDir::toNativeSeparators(root)));
    }

#ifndef Q_OS_MACOS
    void test_folderIgnoreList_preservesImportedLineEndings_data()
    {
        QTest::addColumn<bool>("accept");
        QTest::newRow("read") << false;
        QTest::newRow("accept") << true;
    }

    void test_folderIgnoreList_preservesImportedLineEndings()
    {
        QFETCH(bool, accept);
        QVERIFY(helper.fm->map().isEmpty()); // Accept must not schedule or modify any sync connection.
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        QFile file(folder.filePath(u".sync-exclude.lst"_s));
        const auto imported = "*.bak\r\n*.tmp"_ba;
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(imported), imported.size());
        file.close();

        IgnoreListEditor editor(nullptr, folder.path());
        const auto ignoreTable = editor.findChild<IgnoreListTableWidget *>();
        QVERIFY(ignoreTable);
        const auto table = ignoreTable->findChild<QTableWidget *>(u"tableWidget"_s);
        QVERIFY(table);
        QCOMPARE(table->rowCount(), 2);
        QVERIFY(table->item(0, 0));
        QVERIFY(table->item(1, 0));
        const auto firstPattern = table->item(0, 0)->text();
        const auto lastPattern = table->item(1, 0)->text();

        if (accept) {
            editor.accept();
        }

        QVERIFY(file.open(QIODevice::ReadOnly));
        auto contents = file.readAll();
        if (accept) {
            // Terminators may be normalized, but neither rule may be changed.
            contents.replace("\r\n", "\n");
            if (contents.endsWith('\n')) {
                contents.chop(1);
            }
            QCOMPARE(contents, "*.bak\n*.tmp"_ba);
        } else {
            QCOMPARE(contents, imported);
        }
        QCOMPARE(firstPattern, u"*.bak"_s);
        QCOMPARE(lastPattern, u"*.tmp"_s);
    }
#endif

    void test_folderIgnoreList_savesOnlyOnAccept()
    {
        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        QFile file(folder.filePath(u".sync-exclude.lst"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("*.bak\n"), 6);
        file.close();

        for (const auto accept : {false, true}) {
            IgnoreListEditor editor(nullptr, folder.path());
            const auto table = editor.findChild<IgnoreListTableWidget *>();
            QVERIFY(table);
            table->addPattern(u"*.tmp"_s, false, false);
            if (accept) {
                editor.accept();
            } else {
                editor.reject();
            }
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), accept ? "*.bak\n*.tmp\n"_ba : "*.bak\n"_ba);
            file.close();
        }
    }
};

QTEST_MAIN(TestAccountSettings)
#include "testaccountsettings.moc"
