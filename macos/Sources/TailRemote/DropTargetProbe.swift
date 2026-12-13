import AppKit
import Carbon
import CoreGraphics
import Foundation

struct DropTargetResult: Sendable, Equatable {
    let kind: String   // "folder" | "desktop" | "app" | "downloads"
    let label: String
    let path: String?
    let pasteShortcut: String

    init(kind: String, label: String, path: String? = nil, pasteShortcut: String = "⌘V") {
        self.kind = kind
        self.label = label
        self.path = path
        self.pasteShortcut = pasteShortcut
    }

    var jsonObject: [String: Any] {
        var obj: [String: Any] = [
            "kind": kind,
            "label": label,
            "pasteShortcut": pasteShortcut,
        ]
        if let path {
            obj["path"] = path
        }
        return obj
    }
}

/// Lightweight, non-blocking macOS drop-target detector and auto-paste dispatcher.
@MainActor
final class DropTargetProbe {
    private var finderCache: [(windowNumber: Int, path: String?, expiresAt: TimeInterval)] = []
    private static let finderCacheTTL: TimeInterval = 2.5
    private static let ignoredOwners = [
        "Window Server",
        "Dock",
        "Control Center",
        "Notification Center",
        "SystemUIServer",
        "Spotlight",
    ]

    /// Maps normalized `(x, y)` in `[0, 1]` on `displayID` to global CG screen coordinates.
    nonisolated static func screenPoint(normX: Double, normY: Double, displayID: CGDirectDisplayID) -> CGPoint {
        let bounds = CGDisplayBounds(displayID)
        guard bounds.width > 0, bounds.height > 0 else { return .zero }
        let cx = max(0.0, min(1.0, normX))
        let cy = max(0.0, min(1.0, normY))
        return CGPoint(
            x: bounds.origin.x + cx * bounds.width,
            y: bounds.origin.y + cy * bounds.height
        )
    }

    /// Probes the on-screen window under normalized `(x, y)` on `displayID`.
    func probe(normX: Double, normY: Double, displayID: CGDirectDisplayID) async -> DropTargetResult {
        let point = Self.screenPoint(normX: normX, normY: normY, displayID: displayID)
        guard let list = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return DropTargetResult(kind: "downloads", label: "Downloads")
        }

        let myPID = getpid()
        for info in list {
            if (info[kCGWindowOwnerPID as String] as? Int32) == myPID { continue }
            if (info[kCGWindowLayer as String] as? Int) != 0 { continue }
            if ((info[kCGWindowAlpha as String] as? Double) ?? 1.0) <= 0.01 { continue }

            guard let boundsDict = info[kCGWindowBounds as String] as? NSDictionary,
                  let rect = CGRect(dictionaryRepresentation: boundsDict),
                  rect.width >= 2, rect.height >= 2,
                  rect.contains(point) else {
                continue
            }

            let owner = (info[kCGWindowOwnerName as String] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            if owner.isEmpty || Self.ignoredOwners.contains(owner) { continue }

            if owner == "Finder" {
                let windowNumber = (info[kCGWindowNumber as String] as? Int) ?? 0
                if windowNumber != 0,
                   let folderPath = await resolveFinderFolder(windowNumber: windowNumber, bounds: rect) {
                    let url = URL(fileURLWithPath: folderPath).resolvingSymlinksInPath().standardizedFileURL
                    var isDir: ObjCBool = false
                    if FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir),
                       isDir.boolValue,
                       FileManager.default.isWritableFile(atPath: url.path) {
                        let label = url.lastPathComponent.isEmpty ? "Finder" : url.lastPathComponent
                        return DropTargetResult(kind: "folder", label: label, path: url.path)
                    }
                }
                return DropTargetResult(kind: "downloads", label: "Downloads")
            }

            return DropTargetResult(kind: "app", label: owner)
        }

        return DropTargetResult(kind: "desktop", label: "Desktop")
    }

    private func resolveFinderFolder(windowNumber: Int, bounds: CGRect) async -> String? {
        let now = CFAbsoluteTimeGetCurrent()
        if let hit = finderCache.first(where: { $0.windowNumber == windowNumber && $0.expiresAt > now }) {
            return hit.path
        }

        let resolved = await Task.detached(priority: .userInitiated) {
            Self.queryFinderPathViaAppleScript(windowNumber: windowNumber, bounds: bounds)
        }.value

        let expiry = CFAbsoluteTimeGetCurrent() + Self.finderCacheTTL
        finderCache.removeAll { $0.windowNumber == windowNumber || $0.expiresAt <= now }
        if finderCache.count >= 64 { finderCache.removeFirst() }
        finderCache.append((windowNumber, resolved, expiry))
        return resolved
    }

    nonisolated private static func queryFinderPathViaAppleScript(windowNumber: Int, bounds: CGRect) -> String? {
        let script = """
        on run argv
          if (count of argv) < 5 then return ""
          set targetID to (item 1 of argv) as integer
          set tLeft to (item 2 of argv) as integer
          set tTop to (item 3 of argv) as integer
          set tRight to (item 4 of argv) as integer
          set tBottom to (item 5 of argv) as integer
          tell application "Finder"
            if (count of Finder windows) is 0 then return ""
            repeat with w in Finder windows
              try
                if (id of w) is targetID then
                  return POSIX path of (target of w as alias)
                end if
              end try
            end repeat
            repeat with w in Finder windows
              try
                set b to bounds of w
                if ((item 1 of b) - tLeft) >= -2 and ((item 1 of b) - tLeft) <= 2 and ¬
                   ((item 2 of b) - tTop) >= -2 and ((item 2 of b) - tTop) <= 2 and ¬
                   ((item 3 of b) - tRight) >= -2 and ((item 3 of b) - tRight) <= 2 and ¬
                   ((item 4 of b) - tBottom) >= -2 and ((item 4 of b) - tBottom) <= 2 then
                  return POSIX path of (target of w as alias)
                end if
              end try
            end repeat
          end tell
          return ""
        end run
        """
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        proc.arguments = [
            "-e", script, "--",
            String(windowNumber),
            String(Int(bounds.minX.rounded())),
            String(Int(bounds.minY.rounded())),
            String(Int(bounds.maxX.rounded())),
            String(Int(bounds.maxY.rounded())),
        ]
        let outPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = FileHandle.nullDevice

        let done = DispatchSemaphore(value: 0)
        proc.terminationHandler = { _ in done.signal() }
        do {
            try proc.run()
        } catch {
            return nil
        }

        if done.wait(timeout: .now() + .milliseconds(600)) == .timedOut {
            proc.terminate()
            return nil
        }
        guard proc.terminationStatus == 0 else { return nil }
        let data = outPipe.fileHandleForReading.readDataToEndOfFile()
        guard let raw = String(data: data, encoding: .utf8)?.trimmingCharacters(in: .whitespacesAndNewlines),
              !raw.isEmpty else {
            return nil
        }
        return raw.hasSuffix("/") && raw.count > 1 ? String(raw.dropLast()) : raw
    }

    /// Clicks at `(normX, normY)` to focus the target app window and sends `⌘V`.
    /// Returns `true` if events were posted, `false` if Accessibility/PostEvent permission is unavailable.
    func pasteAt(normX: Double, normY: Double, displayID: CGDirectDisplayID) async -> Bool {
        guard CGPreflightPostEventAccess() else { return false }
        let point = Self.screenPoint(normX: normX, normY: normY, displayID: displayID)
        let source = CGEventSource(stateID: .hidSystemState)

        // Focus target window at drop point.
        if let move = CGEvent(mouseEventSource: source, mouseType: .mouseMoved, mouseCursorPosition: point, mouseButton: .left),
           let down = CGEvent(mouseEventSource: source, mouseType: .leftMouseDown, mouseCursorPosition: point, mouseButton: .left),
           let up = CGEvent(mouseEventSource: source, mouseType: .leftMouseUp, mouseCursorPosition: point, mouseButton: .left) {
            move.post(tap: .cghidEventTap)
            down.post(tap: .cghidEventTap)
            up.post(tap: .cghidEventTap)
        } else {
            return false
        }

        try? await Task.sleep(for: .milliseconds(45))

        let vKey = CGKeyCode(kVK_ANSI_V)
        guard let keyDown = CGEvent(keyboardEventSource: source, virtualKey: vKey, keyDown: true),
              let keyUp = CGEvent(keyboardEventSource: source, virtualKey: vKey, keyDown: false) else {
            return false
        }
        keyDown.flags = .maskCommand
        keyUp.flags = .maskCommand
        keyDown.post(tap: .cghidEventTap)
        keyUp.post(tap: .cghidEventTap)
        return true
    }
}
