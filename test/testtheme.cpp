/*
 * SPDX-FileCopyrightText: 2021 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <QTest>

#if defined(Q_OS_LINUX) && !defined(TOKEN_AUTH_ONLY)
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QPainter>
#include <QSvgRenderer>
#include <QTemporaryDir>
#endif

#include "config.h"
#include "configfile.h"
#include "iconutils.h"
#include "logger.h"
#include "theme.h"
#include "themeutils.h"

#include <QPalette>
#include <QScopeGuard>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

using namespace Qt::StringLiterals;

class TestTheme : public QObject
{
    Q_OBJECT

public:
    TestTheme()
    {
        Q_INIT_RESOURCE(resources);
        Q_INIT_RESOURCE(theme);
    }

private Q_SLOTS:
    void initTestCase()
    {
        OCC::Logger::instance()->setLogFlush(true);
        OCC::Logger::instance()->setLogDebug(true);

        QStandardPaths::setTestModeEnabled(true);
    }

    void testSettingsPanelTextContrast_data()
    {
        QTest::addColumn<QString>("window");
        QTest::addColumn<QString>("foreground");
        QTest::addColumn<QString>("candidate");
        QTest::addColumn<QString>("expected");
        QTest::newRow("dark incompatible role") << u"#000000"_s << u"#ffffff"_s << u"#fdfdfd"_s << u"#0f0f0f"_s;
        QTest::newRow("dark readable role") << u"#000000"_s << u"#ffffff"_s << u"#404040"_s << u"#404040"_s;
        QTest::newRow("light incompatible role") << u"#ffffff"_s << u"#000000"_s << u"#101010"_s << u"#f7f7f7"_s;
        QTest::newRow("preserve readable window") << u"#767676"_s << u"#ffffff"_s << u"#767676"_s << u"#767676"_s;
        QTest::newRow("preserve after RGB rounding") << u"#0f8120"_s << u"#ffffff"_s << u"#0f8120"_s << u"#0f8120"_s;
        QTest::newRow("preserve low-contrast palette") << u"#eeeeee"_s << u"#ffffff"_s << u"#dddddd"_s << u"#dddddd"_s;
    }

    void testSettingsPanelTextContrast()
    {
        QFETCH(QString, window);
        QFETCH(QString, foreground);
        QFETCH(QString, candidate);
        QFETCH(QString, expected);

        QPalette palette;
        palette.setColor(QPalette::Window, QColor(window));
        palette.setColor(QPalette::WindowText, QColor(foreground));
#ifdef Q_OS_WIN
        palette.setColor(QPalette::AlternateBase, QColor(candidate));
#else
        palette.setColor(QPalette::Light, QColor(candidate));
#endif
        QCOMPARE(OCC::Theme::settingsPanelColor(palette).name(), expected);
    }

#if defined(Q_OS_LINUX) && !defined(TOKEN_AUTH_ONLY)
    void testLinuxColoredSyncTrayIcon_data()
    {
        QTest::addColumn<bool>("trayFirst");
        QTest::newRow("nontray first") << false;
        QTest::newRow("tray first") << true;
    }

    void testLinuxColoredSyncTrayIcon()
    {
        QFETCH(bool, trayFirst);

        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto themeName = u"tray-test"_s;
        const auto themeDirectory = directory.filePath(themeName);
        QVERIFY(QDir().mkpath(themeDirectory + u"/16x16/status"_s));
        QFile index(themeDirectory + u"/index.theme"_s);
        QVERIFY(index.open(QIODevice::WriteOnly));
        const QByteArray themeIndex =
            "[Icon Theme]\nName=Tray Test\nComment=Synthetic icon selection\nDirectories=16x16/status\n"
            "[16x16/status]\nSize=16\nType=Fixed\nContext=Status\n";
        QCOMPARE(index.write(themeIndex), themeIndex.size());
        index.close();

        const QSize iconSize(16, 16);
        const auto syncName = u"state-sync"_s;
        const auto okName = u"state-ok"_s;
        QImage systemImage(iconSize, QImage::Format_ARGB32_Premultiplied);
        systemImage.fill(Qt::magenta);
        QVERIFY(systemImage.save(themeDirectory + u"/16x16/status/state-sync.png"_s));
        auto successImage = systemImage;
        successImage.fill(Qt::cyan);
        QVERIFY(successImage.save(themeDirectory + u"/16x16/status/state-ok.png"_s));

        const auto oldName = QIcon::themeName();
        const auto oldPaths = QIcon::themeSearchPaths();
        const auto restoreTheme = qScopeGuard([&] {
            QIcon::setThemeSearchPaths(oldPaths);
            QIcon::setThemeName(oldName);
        });
        QIcon::setThemeSearchPaths({directory.path()});
        QIcon::setThemeName(themeName);
        QVERIFY(QIcon::hasThemeIcon(syncName));
        QVERIFY(QIcon::hasThemeIcon(okName));

        const auto oldSession = qgetenv("DESKTOP_SESSION");
        const auto restoreSession = qScopeGuard([&] {
            if (oldSession.isNull()) {
                qunsetenv("DESKTOP_SESSION");
            } else {
                qputenv("DESKTOP_SESSION", oldSession);
            }
        });
        qunsetenv("DESKTOP_SESSION");

        // A fresh cache per row catches either call order without touching the application singleton.
        struct TestIconTheme : OCC::Theme
        {
            using OCC::Theme::themeIcon;
            using OCC::Theme::themeImagePath;
        } theme;

        constexpr auto format = QImage::Format_ARGB32_Premultiplied;
        const auto imageFor = [&](const QIcon &icon) {
            return icon.pixmap(iconSize, 1.0).toImage().convertToFormat(format);
        };
        const auto bundledPath = theme.themeImagePath(syncName, iconSize.width());
        QImage bundledImage;
        if (bundledPath.endsWith(u".svg"_s)) {
            QSvgRenderer renderer(bundledPath);
            QVERIFY(renderer.isValid());
            bundledImage = QImage(iconSize, format);
            bundledImage.fill(Qt::transparent);
            QPainter painter(&bundledImage);
            renderer.render(&painter);
        } else {
            bundledImage = QImage(bundledPath).convertToFormat(format);
        }
        QVERIFY(!bundledImage.isNull());
        QVERIFY(bundledImage != systemImage);

        const auto firstIcon = theme.themeIcon(syncName, trayFirst);
        const auto secondIcon = theme.themeIcon(syncName, !trayFirst);
        const auto trayIcon = trayFirst ? firstIcon : secondIcon;
        const auto windowIcon = trayFirst ? secondIcon : firstIcon;
        QVERIFY(trayIcon.name() != syncName);
        QCOMPARE(imageFor(trayIcon), bundledImage);
        QCOMPARE(windowIcon.name(), syncName);
        QCOMPARE(imageFor(windowIcon), systemImage);
        QCOMPARE(imageFor(theme.themeIcon(okName, true)), successImage);

        using OCC::SyncResult;
        QCOMPARE(imageFor(theme.syncStateIcon(SyncResult::SyncRunning, true)), bundledImage);
        QCOMPARE(imageFor(theme.syncStateIcon(SyncResult::Success, true)), successImage);
        QVERIFY(bundledImage != successImage);
        QCOMPARE(imageFor(theme.syncStateIcon(SyncResult::SyncPrepare, true)), bundledImage);
        QCOMPARE(imageFor(theme.syncStateIcon(SyncResult::SyncPrepare, false)), successImage);

        theme.setSystrayUseMonoIcons(true);
        QCOMPARE(theme.themeIcon(syncName, true).name(), syncName);
        QCOMPARE(imageFor(theme.themeIcon(syncName, true)), systemImage);
        theme.setSystrayUseMonoIcons(false);
        QCOMPARE(imageFor(theme.themeIcon(syncName, true)), bundledImage);
    }
#endif

    void testUpdateCheckUrlMatchesBranding()
    {
        const auto url = OCC::Theme::instance()->updateCheckUrl();
#ifdef APPLICATION_UPDATE_URL
        QCOMPARE(url, QString::fromUtf8(APPLICATION_UPDATE_URL));
#else
        QVERIFY(url.isEmpty());
#endif
    }

    void testWizardHideSelfHostButtonMatchesBranding()
    {
        const auto theme = OCC::Theme::instance();
        const auto hidden = static_cast<bool>(WIZARD_HIDE_SELF_HOST_BUTTON);

        QCOMPARE(theme->wizardHideSelfHostButton(), hidden);
        QCOMPARE(theme->property("wizardHideSelfHostButton").toBool(), hidden);
    }

    void testWizardSignupMatchesBranding()
    {
        const auto theme = OCC::Theme::instance();
        const auto hidden = static_cast<bool>(WIZARD_HIDE_SIGNUP_BUTTON);

        QCOMPARE(theme->wizardHideSignupButton(), hidden);
        QCOMPARE(theme->property("wizardHideSignupButton").toBool(), hidden);
#ifdef APPLICATION_SIGNUP_URL
        const auto configured = QString::fromUtf8(APPLICATION_SIGNUP_URL);
#else
        const auto configured = QString();
#endif
        QCOMPARE(theme->wizardSignupUrl(), OCC::Theme::signupUrlForBranding(configured));
    }

    void testSignupUrlForBranding_data()
    {
        QTest::addColumn<QString>("configured");
        QTest::addColumn<QUrl>("expected");

        const auto defaultUrl = QUrl(u"https://nextcloud.com/sign-up/?flow=V3"_s);
        const auto custom = u"https://signup.example.com/register?plan=business&source=desktop"_s;
        const auto http = u"http://signup.example.com:8080/register"_s;
        const auto encoded = u"https://signup.example.com/register?next=%2Ffiles&offer=$monthly#plans"_s;
        const auto encodedBraces = u"https://signup.example.com/register?offer=$%7Bcloud%7D;trial=1"_s;
        QTest::newRow("empty uses default") << QString() << defaultUrl;
        QTest::newRow("custom HTTPS") << custom << QUrl(custom);
        QTest::newRow("custom HTTP") << http << QUrl(http);
        QTest::newRow("query and fragment preserved") << encoded << QUrl(encoded);
        QTest::newRow("encoded query characters") << encodedBraces << QUrl(encodedBraces);
        QTest::newRow("relative URL") << u"/register"_s << defaultUrl;
        QTest::newRow("missing host") << u"https:///register"_s << defaultUrl;
        QTest::newRow("file URL") << u"file:///tmp/register"_s << defaultUrl;
        QTest::newRow("javascript URL") << u"javascript:alert(1)"_s << defaultUrl;
        QTest::newRow("invalid escape") << u"https://signup.example.com/%zz"_s << defaultUrl;
        QTest::newRow("unencoded braces") << u"https://signup.example.com/register?offer=${cloud}"_s << defaultUrl;
        QTest::newRow("credentials") << u"https://user:password@signup.example.com/register"_s << defaultUrl;
        QTest::newRow("empty credentials") << u"https://@signup.example.com/register"_s << defaultUrl;
        QTest::newRow("leading whitespace") << u" https://signup.example.com/register"_s << defaultUrl;
        QTest::newRow("trailing whitespace") << u"https://signup.example.com/register "_s << defaultUrl;
        QTest::newRow("line break") << u"https://signup.example.com/reg\nister"_s << defaultUrl;
    }

    void testSignupUrlForBranding()
    {
        QFETCH(QString, configured);
        QFETCH(QUrl, expected);

        QCOMPARE(OCC::Theme::signupUrlForBranding(configured), expected);
    }

    void testHidpiFileName_darkBackground_returnPathToWhiteIcon()
    {
        FakePaintDevice paintDevice;
        const QColor backgroundColor("#000000");
        const QString iconName("icon-name");

        const auto iconPath = OCC::Theme::hidpiFileName(iconName + ".png", backgroundColor, &paintDevice);

        QCOMPARE(iconPath, ":/client/theme/white/" + iconName + ".png");
    }

    void testHidpiFileName_lightBackground_returnPathToBlackIcon()
    {
        FakePaintDevice paintDevice;
        const QColor backgroundColor("#ffffff");
        const QString iconName("icon-name");

        const auto iconPath = OCC::Theme::hidpiFileName(iconName + ".png", backgroundColor, &paintDevice);

        QCOMPARE(iconPath, ":/client/theme/black/" + iconName + ".png");
    }

    void testHidpiFileName_hidpiDevice_returnHidpiIconPath()
    {
        FakePaintDevice paintDevice;
        paintDevice.setHidpi(true);
        const QColor backgroundColor("#000000");
        const QString iconName("wizard-files");

        const auto iconPath = OCC::Theme::hidpiFileName(iconName + ".png", backgroundColor, &paintDevice);

        QCOMPARE(iconPath, ":/client/theme/white/" + iconName + "@2x.png");
    }

    void testIsDarkColor_nextcloudBlue_returnTrue()
    {
        const QColor color(0, 130, 201);

        const auto result = OCC::Theme::isDarkColor(color);

        QCOMPARE(result, true);
    }

    void testIsDarkColor_lightColor_returnFalse()
    {
        const QColor color(255, 255, 255);

        const auto result = OCC::Theme::isDarkColor(color);

        QCOMPARE(result, false);
    }

    void testIsDarkColor_darkColor_returnTrue()
    {
        const QColor color(0, 0, 0);

        const auto result = OCC::Theme::isDarkColor(color);

        QCOMPARE(result, true);
    }

    void testIsHidpi_hidpi_returnTrue()
    {
        FakePaintDevice paintDevice;
        paintDevice.setHidpi(true);

        QCOMPARE(OCC::Theme::isHidpi(&paintDevice), true);
    }

    void testIsHidpi_lowdpi_returnFalse()
    {
        FakePaintDevice paintDevice;
        paintDevice.setHidpi(false);

        QCOMPARE(OCC::Theme::isHidpi(&paintDevice), false);
    }

    void testWizardSelectiveSyncDefaultNothing_readsConfiguration()
    {
        OCC::ConfigFile::setDeviceSourcesFactory([] {
            return std::vector<std::unique_ptr<OCC::SettingSource>>{};
        });
        const auto restoreDeviceSources = qScopeGuard([] {
            OCC::ConfigFile::setDeviceSourcesFactory({});
        });
        auto config = OCC::ConfigFile();
        auto settings = QSettings(config.configFile(), QSettings::IniFormat);
        const auto key = QString::fromLatin1(OCC::ConfigFile::wizardSelectiveSyncDefaultNothingC);
        const auto hadOriginalValue = settings.contains(key);
        const auto originalValue = settings.value(key);
        const auto restoreConfiguration = qScopeGuard([&settings, &key, hadOriginalValue, originalValue] {
            if (hadOriginalValue) {
                settings.setValue(key, originalValue);
            } else {
                settings.remove(key);
            }
            settings.sync();
        });

        settings.remove(key);
        settings.sync();
        QCOMPARE(config.wizardSelectiveSyncDefaultNothing(), false);

        settings.setValue(key, true);
        settings.sync();
        QCOMPARE(config.wizardSelectiveSyncDefaultNothing(), true);
        QCOMPARE(OCC::Theme::instance()->wizardSelectiveSyncDefaultNothing(), true);

        settings.setValue(key, false);
        settings.sync();
        QCOMPARE(config.wizardSelectiveSyncDefaultNothing(), false);
        QCOMPARE(OCC::Theme::instance()->wizardSelectiveSyncDefaultNothing(), false);
    }
};

#if defined(Q_OS_LINUX) && !defined(TOKEN_AUTH_ONLY)
QTEST_MAIN(TestTheme)
#else
QTEST_GUILESS_MAIN(TestTheme)
#endif
#include "testtheme.moc"
