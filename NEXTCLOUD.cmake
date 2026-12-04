# SPDX-FileCopyrightText: 2017 Nextcloud GmbH and Nextcloud contributors
# SPDX-FileCopyrightText: 2012 ownCloud GmbH
# SPDX-License-Identifier: GPL-2.0-or-later
#
set( APPLICATION_NAME       "sloptop" )
set( APPLICATION_SHORTNAME  "sloptop" )
set( APPLICATION_EXECUTABLE "sloptop" )
set( APPLICATION_ICON_NAME  "sloptop" )
set( APPLICATION_CONFIG_NAME "${APPLICATION_EXECUTABLE}" )
set( APPLICATION_DOMAIN     "claudiocambra.com" )
set( APPLICATION_VENDOR     "Claudio Cambra" )
set( APPLICATION_UPDATE_URL "" CACHE STRING "Sloptop update feed URL" )
set( APPLICATION_SPARKLE_PUBLIC_ED_KEY "" CACHE STRING "Base64-encoded Sparkle EdDSA public key for macOS updates" )
set( APPLICATION_HELP_URL   "" CACHE STRING "URL for the help menu" )

# Use the Sloptop Icon Composer artwork when the native toolchain supports it.
# Older toolchains use the SVG through the legacy .icns pipeline.
if(APPLE)
    execute_process(COMMAND sw_vers -productVersion
        OUTPUT_VARIABLE _macos_product_version RESULT_VARIABLE _macos_ver_result
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND xcodebuild -version
        OUTPUT_VARIABLE _xcodebuild_version_raw RESULT_VARIABLE _xcode_ver_result
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)

    set(MACOS_ICON_COMPOSER_TOOLCHAIN_SUPPORTED OFF)
    if(_macos_ver_result EQUAL 0 AND _xcode_ver_result EQUAL 0)
        string(REGEX MATCH "Xcode ([0-9]+\\.[0-9]+)" _ "${_xcodebuild_version_raw}")
        set(_xcode_version "${CMAKE_MATCH_1}")
        message(STATUS "Detected build environment: macOS ${_macos_product_version}, Xcode ${_xcode_version}")
        if(_macos_product_version VERSION_GREATER_EQUAL "26.5"
           AND _xcode_version VERSION_GREATER_EQUAL "26.5")
            set(MACOS_ICON_COMPOSER_TOOLCHAIN_SUPPORTED ON)
        endif()
    endif()

    if(NOT DEFINED MACOS_USE_ICON_COMPOSER)
        if(EXISTS "${CMAKE_SOURCE_DIR}/theme/colored/AppIcon.icon/icon.json"
           AND MACOS_ICON_COMPOSER_TOOLCHAIN_SUPPORTED)
            set(MACOS_USE_ICON_COMPOSER ON)
            message(STATUS "Using Icon Composer (.icon) format for the macOS app icon.")
        else()
            set(MACOS_USE_ICON_COMPOSER OFF)
        endif()
    endif()

    if(NOT MACOS_USE_ICON_COMPOSER)
        message(STATUS "macOS app icon: using legacy ECM .icns pipeline.")
    endif()
endif()

set( APPLICATION_ICON_SET   "SVG" )
set( APPLICATION_SERVER_URL "" CACHE STRING "URL for the server to use. If entered, the UI field will be pre-filled with it" )
set( APPLICATION_SERVER_URL_ENFORCE ON ) # If set and APPLICATION_SERVER_URL is defined, the server can only connect to the pre-defined URL
set( APPLICATION_REV_DOMAIN "com.claudiocambra.sloptop" )
set( APPLICATION_REV_DOMAIN_DBUS "sloptop.claudiocambra.com" )
set( DEVELOPMENT_TEAM "" CACHE STRING "Apple Development Team ID" )
set( APPLICATION_VIRTUALFILE_SUFFIX "sloptop" CACHE STRING "Virtual file suffix (not including the .)")
set( APPLICATION_OCSP_STAPLING_ENABLED OFF )
set( APPLICATION_FORBID_BAD_SSL OFF )

set( LINUX_PACKAGE_SHORTNAME "sloptop" )
set( LINUX_APPLICATION_ID "${APPLICATION_REV_DOMAIN}")
if(LINUX)
    set( APPLICATION_ICON_NAME "${LINUX_APPLICATION_ID}" )
endif()

set( THEME_CLASS            "NextcloudTheme" )
set( WIN_SETUP_BITMAP_PATH  "${CMAKE_SOURCE_DIR}/admin/win/nsi" )

set( MAC_INSTALLER_BACKGROUND_FILE "${CMAKE_SOURCE_DIR}/admin/osx/installer-background.png" CACHE STRING "The MacOSX installer background image")

# set( THEME_INCLUDE          "${OEM_THEME_DIR}/mytheme.h" )
# set( APPLICATION_LICENSE    "${OEM_THEME_DIR}/license.txt )

## Updater options
option( BUILD_UPDATER "Build updater" OFF )
if(BUILD_UPDATER AND NOT APPLICATION_UPDATE_URL)
    message(FATAL_ERROR "BUILD_UPDATER requires an explicit Sloptop update feed.")
endif()
if(BUILD_UPDATER AND APPLICATION_UPDATE_URL MATCHES "^https?://updates[.]nextcloud[.]org([/:]|$)")
    message(FATAL_ERROR "Sloptop cannot use the official Nextcloud update feed.")
endif()
if(APPLE AND BUILD_UPDATER AND NOT APPLICATION_SPARKLE_PUBLIC_ED_KEY)
    message(FATAL_ERROR "The macOS updater requires an explicit Sloptop Sparkle public key.")
endif()

option( WITH_PROVIDERS "Build with providers list" ON )

option( ENFORCE_VIRTUAL_FILES_SYNC_FOLDER "Enforce use of virtual files sync folder when available" OFF )
option( DISABLE_VIRTUAL_FILES_SYNC_FOLDER "Disable use of virtual files sync folder even when available" OFF )

option(ENFORCE_SINGLE_ACCOUNT "Enforce use of a single account in desktop client" OFF)

option( DO_NOT_USE_PROXY "Do not use system wide proxy, instead always do a direct connection to server" OFF )

option( WIN_DISABLE_USERNAME_PREFILL "Do not prefill the Windows user name when creating a new account" OFF )

## Theming options
set(NEXTCLOUD_BACKGROUND_COLOR "#161A27" CACHE STRING "Default Nextcloud background color")
set( APPLICATION_WIZARD_HEADER_BACKGROUND_COLOR ${NEXTCLOUD_BACKGROUND_COLOR} CACHE STRING "Hex color of the wizard header background")
set( APPLICATION_WIZARD_HEADER_TITLE_COLOR "#ffffff" CACHE STRING "Hex color of the text in the wizard header")
option( APPLICATION_WIZARD_USE_CUSTOM_LOGO "Use the logo from ':/client/theme/colored/wizard_logo.(png|svg)' else the default application icon is used" OFF )

#
## Windows Shell Extensions & MSI - IMPORTANT: Generate new GUIDs for custom builds with "guidgen" or "uuidgen"
#
if(WIN32)
    # Context Menu
    set( WIN_SHELLEXT_CONTEXT_MENU_GUID      "{9889EC2D-6D06-4108-AA30-983BEC32EC76}" )

    # Overlays
    set( WIN_SHELLEXT_OVERLAY_GUID_ERROR     "{41FE833B-D941-48F1-86E2-2DD2492E5D05}" )
    set( WIN_SHELLEXT_OVERLAY_GUID_OK        "{ACE65090-EC30-4512-88AC-97857A9D02F1}" )
    set( WIN_SHELLEXT_OVERLAY_GUID_OK_SHARED "{88C6D11C-CE01-468B-A914-6D14306CD8F5}" )
    set( WIN_SHELLEXT_OVERLAY_GUID_SYNC      "{DC2F746D-54EE-478D-B90F-5D0BABA4B076}" )
    set( WIN_SHELLEXT_OVERLAY_GUID_WARNING   "{3F9F1D02-C9BC-44EB-94FA-9F25B939E93C}" )

    # MSI Upgrade Code (without brackets)
    set( WIN_MSI_UPGRADE_CODE                "2160E34B-EF37-4F33-B591-61EE495C2EBC" )

    # UpgradeCode (without brackets) of a legacy MSI product to replace set via brander
    set( WIN_MSI_LEGACY_UPGRADE_CODE         "" )

    # Windows build options
    option( BUILD_WIN_MSI "Build MSI scripts and helper DLL" OFF )
    option( BUILD_WIN_TOOLS "Build Win32 migration tools" OFF )
endif()

if (APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_GREATER_EQUAL 11.0)
    option( BUILD_FILE_PROVIDER_MODULE "Build the macOS virtual files File Provider module" OFF )
endif()
