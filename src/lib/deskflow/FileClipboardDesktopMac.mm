/*
 * SPDX-FileCopyrightText: (C) 2026 KeyboardMouseShareMaster contributors
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */
#include "deskflow/FileClipboardDesktop.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>

namespace deskflow {
namespace {
constexpr int64_t replayTag = 0x4b4d534d4650;
using Window = std::shared_ptr<const void>;

Window focus()
{
  const auto front = NSWorkspace.sharedWorkspace.frontmostApplication;
  if (![front.bundleIdentifier isEqualToString:@"com.apple.finder"]) {
    return {};
  }
  auto finder = AXUIElementCreateApplication(front.processIdentifier);
  CFTypeRef focusedElement = nullptr, role = nullptr;
  if (AXUIElementCopyAttributeValue(finder, kAXFocusedUIElementAttribute, &focusedElement) == kAXErrorSuccess) {
    AXUIElementCopyAttributeValue(static_cast<AXUIElementRef>(focusedElement), kAXRoleAttribute, &role);
    CFRelease(focusedElement);
  }
  const bool editing = role && (CFEqual(role, kAXTextFieldRole) || CFEqual(role, kAXTextAreaRole));
  if (role) {
    CFRelease(role);
  }
  if (editing) {
    CFRelease(finder);
    return {};
  }
  CFTypeRef window = nullptr;
  AXUIElementCopyAttributeValue(finder, kAXFocusedWindowAttribute, &window);
  CFRelease(finder);
  if (!window) {
    return {};
  }
  CFTypeRef subrole = nullptr;
  AXUIElementCopyAttributeValue(static_cast<AXUIElementRef>(window), kAXSubroleAttribute, &subrole);
  const bool standard = subrole && CFEqual(subrole, kAXStandardWindowSubrole);
  if (subrole) {
    CFRelease(subrole);
  }
  Window retained(window, CFRelease);
  return standard ? retained : Window{};
}

QString location(const Window &window)
{
  CFTypeRef value = nullptr;
  auto element = static_cast<AXUIElementRef>(window.get());
  if (AXUIElementCopyAttributeValue(element, kAXDocumentAttribute, &value) != kAXErrorSuccess) {
    AXUIElementCopyAttributeValue(element, kAXTitleAttribute, &value);
  }
  if (!value) {
    return {};
  }
  const auto result =
      CFGetTypeID(value) == CFStringGetTypeID() ? QString::fromCFString(static_cast<CFStringRef>(value)) : QString{};
  CFRelease(value);
  return result;
}

class Shortcut final : public QObject
{
public:
  explicit Shortcut(FileClipboardDesktop *desktop) : QObject(desktop), m_desktop(desktop)
  {
  }
  ~Shortcut() override
  {
    if (m_source) {
      CFRunLoopRemoveSource(CFRunLoopGetMain(), m_source, kCFRunLoopCommonModes);
      CFRelease(m_source);
    }
    if (m_tap) {
      CFMachPortInvalidate(m_tap);
      CFRelease(m_tap);
    }
  }

  bool install()
  {
    if (!CGPreflightPostEventAccess()) {
      return false;
    }
    m_tap = CGEventTapCreate(
        kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
        CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp), handle, this
    );
    if (!m_tap) {
      return false;
    }
    m_source = CFMachPortCreateRunLoopSource(nullptr, m_tap, 0);
    if (!m_source) {
      return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), m_source, kCFRunLoopCommonModes);
    CGEventTapEnable(m_tap, true);
    return true;
  }

private:
  static CGEventRef handle(CGEventTapProxy, CGEventType type, CGEventRef event, void *context)
  {
    return static_cast<Shortcut *>(context)->key(type, event);
  }

  CGEventRef key(CGEventType type, CGEventRef event)
  {
    if (type == kCGEventTapDisabledByTimeout) {
      m_swallowRelease = false;
      CGEventTapEnable(m_tap, true);
      return event;
    }
    if (type == kCGEventTapDisabledByUserInput) {
      m_swallowRelease = false;
      return event;
    }
    if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == replayTag ||
        CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode) != kVK_ANSI_V) {
      return event;
    }
    if (m_swallowRelease) {
      if (type == kCGEventKeyUp) {
        m_swallowRelease = false;
      }
      return nullptr;
    }
    constexpr auto modifiers =
        kCGEventFlagMaskCommand | kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskShift;
    if (type != kCGEventKeyDown || !m_desktop->hasOffer() ||
        (CGEventGetFlags(event) & modifiers) != kCGEventFlagMaskCommand) {
      return event;
    }
    const auto window = focus();
    const auto originalLocation = window ? location(window) : QString{};
    if (originalLocation.isEmpty()) {
      return event;
    }
    m_swallowRelease = m_desktop->beginPaste([window, originalLocation] {
      const auto current = focus();
      return current && CFEqual(window.get(), current.get()) && location(current) == originalLocation;
    });
    return m_swallowRelease ? nullptr : event;
  }

  FileClipboardDesktop *m_desktop;
  CFMachPortRef m_tap = nullptr;
  CFRunLoopSourceRef m_source = nullptr;
  bool m_swallowRelease = false;
};
} // namespace

bool FileClipboardDesktop::installShortcut()
{
  auto *shortcut = new Shortcut(this);
  return shortcut->install();
}

uint64_t FileClipboardDesktop::clipboardSequence()
{
  return static_cast<uint64_t>(NSPasteboard.generalPasteboard.changeCount);
}

std::optional<QStringList> FileClipboardDesktop::readFiles()
{
  @autoreleasepool {
    const auto pasteboard = NSPasteboard.generalPasteboard;
    if (![pasteboard.types containsObject:NSPasteboardTypeFileURL]) {
      return QStringList{};
    }
    const auto *urls = [pasteboard readObjectsForClasses:@[ NSURL.class ]
                                                 options:@{
                                                   NSPasteboardURLReadingFileURLsOnlyKey : @YES
                                                 }];
    QStringList paths;
    for (NSURL *url in urls) {
      if (url.isFileURL && (url.host.length == 0 || [url.host isEqualToString:@"localhost"])) {
        paths.append(QString::fromNSString(url.path));
      } else {
        return QStringList{};
      }
    }
    return paths;
  }
}

bool FileClipboardDesktop::publishFiles(const QStringList &paths)
{
  @autoreleasepool {
    const auto urls = [NSMutableArray<NSURL *> arrayWithCapacity:paths.size()];
    for (const auto &path : paths) {
      [urls addObject:[NSURL fileURLWithPath:path.toNSString() isDirectory:NO]];
    }
    const auto pasteboard = NSPasteboard.generalPasteboard;
    [pasteboard clearContents];
    return [pasteboard writeObjects:urls];
  }
}

void FileClipboardDesktop::replayPaste()
{
  auto source = CGEventSourceCreate(kCGEventSourceStatePrivate);
  if (!source) {
    return;
  }
  for (const bool down : {true, false}) {
    if (auto event = CGEventCreateKeyboardEvent(source, kVK_ANSI_V, down)) {
      CGEventSetFlags(event, kCGEventFlagMaskCommand);
      CGEventSetIntegerValueField(event, kCGEventSourceUserData, replayTag);
      CGEventPost(kCGSessionEventTap, event);
      CFRelease(event);
    }
  }
  CFRelease(source);
}

} // namespace deskflow
