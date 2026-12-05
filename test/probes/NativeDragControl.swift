// SPDX-FileCopyrightText: 2026 Claudio Cambra
// SPDX-License-Identifier: GPL-2.0-or-later
import AppKit
import CoreGraphics
import CoreFoundation
import Darwin
import Dispatch

func inconclusive(_ reason: String) -> Never {
    print("CONTROL_INCONCLUSIVE: \(reason)")
    fflush(stdout)
    exit(2)
}

// CG bounds are in the same top-origin global coordinate space as CGEvent.
func firstRegularWindow(at point: CGPoint) -> [String: Any]? {
    let options: CGWindowListOption = [.optionOnScreenOnly, .excludeDesktopElements]
    guard let windows = CGWindowListCopyWindowInfo(options, kCGNullWindowID)
            as? [[String: Any]] else { return nil }
    return windows.first { row in
        guard (row[kCGWindowLayer as String] as? NSNumber)?.intValue == 0,
              let bounds = row[kCGWindowBounds as String] as? [String: Any],
              let rect = CGRect(dictionaryRepresentation: bounds as CFDictionary)
        else { return false }
        return rect.contains(point)
    }
}

guard CGPreflightPostEventAccess() else {
    inconclusive("event posting not already granted")
}
let app = NSApplication.shared
guard app.setActivationPolicy(.regular), NSScreen.main != nil else {
    inconclusive("no usable graphical session")
}
let window = NSWindow(
    contentRect: NSRect(x: 0, y: 0, width: 360, height: 210),
    styleMask: [.titled, .closable, .resizable],
    backing: .buffered,
    defer: false)
window.title = "Sloptop native drag control"
window.isMovable = true
window.isMovableByWindowBackground = false
window.center()
app.finishLaunching()
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps: true)
let ownPID = getpid()

// Use a serial background queue: AppKit can enter a tracking loop after down.
let gestureQueue = DispatchQueue(label: "sloptop.native-drag.control")
DispatchQueue.global().asyncAfter(deadline: .now() + 8) {
    inconclusive("native control watchdog expired")
}

DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
    guard app.isActive, window.isKeyWindow,
          NSWorkspace.shared.frontmostApplication?.processIdentifier == ownPID,
          let screen = window.screen else {
        inconclusive("fixture is not the frontmost key window")
    }
    let initial = window.frame
    let titleHeight = initial.height - window.contentLayoutRect.maxY
    guard (14...50).contains(titleHeight),
          screen.visibleFrame.contains(initial.insetBy(dx: -60, dy: -60)),
          let rows = CGWindowListCopyWindowInfo(.optionIncludingWindow,
                      CGWindowID(window.windowNumber)) as? [[String: Any]],
          let row = rows.first,
          (row[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value == ownPID,
          let bounds = row[kCGWindowBounds as String] as? [String: Any],
          let rect = CGRect(dictionaryRepresentation: bounds as CFDictionary),
          abs(rect.width - initial.width) < 2,
          abs(rect.height - initial.height) < 2 else {
        inconclusive("titlebar or window bounds cannot be verified")
    }
    let start = CGPoint(x: rect.minX + 0.78 * rect.width, y: rect.minY + titleHeight / 2)
    guard let hit = firstRegularWindow(at: start),
          (hit[kCGWindowNumber as String] as? NSNumber)?.intValue == window.windowNumber,
          (hit[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value == ownPID else {
        inconclusive("intended titlebar is not the top regular window")
    }
    let samples = (1...8).map {
        CGPoint(x: start.x + CGFloat($0) * 5, y: start.y + CGFloat($0) * 4)
    }
    guard let last = samples.last,
          let down = CGEvent(mouseEventSource: nil, mouseType: .leftMouseDown,
                            mouseCursorPosition: start, mouseButton: .left),
          let up = CGEvent(mouseEventSource: nil, mouseType: .leftMouseUp,
                          mouseCursorPosition: last, mouseButton: .left)
    else { inconclusive("could not construct fixture gesture") }
    let drags = samples.compactMap {
        CGEvent(mouseEventSource: nil, mouseType: .leftMouseDragged,
                mouseCursorPosition: $0, mouseButton: .left)
    }
    guard drags.count == samples.count else { inconclusive("incomplete fixture gesture") }
    down.setIntegerValueField(.mouseEventClickState, value: 1)
    up.setIntegerValueField(.mouseEventClickState, value: 1)
    gestureQueue.async {
        // The gesture never leaves its PID, including release.
        down.postToPid(ownPID)
        usleep(70_000)
        for drag in drags {
            drag.postToPid(ownPID)
            usleep(40_000)
        }
        up.postToPid(ownPID)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
            guard app.isActive, window.isKeyWindow else {
                inconclusive("fixture lost focus")
            }
            let final = window.frame
            let dx = final.minX - initial.minX
            let dy = final.minY - initial.minY
            print("initial=\(initial) final=\(final) dx=\(dx) dy=\(dy)")
            guard abs(final.width - initial.width) < 1,
                  abs(final.height - initial.height) < 1,
                  dx >= 10, dy <= -10 else {
                inconclusive("normal titlebar did not move as expected")
            }
            print("CONTROL_PASS: native titlebar moved at unchanged size")
            fflush(stdout)
            exit(0)
        }
    }
}
app.run()
