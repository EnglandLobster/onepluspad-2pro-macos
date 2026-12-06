// SPDX-License-Identifier: BSD-2-Clause-Patent
// ErhaiStatus: lightweight macOS menu bar utility for OnePlus Pad 2 Pro.
// Displays live CPU/memory/charging telemetry, switches OS via ErhaiBootMailbox,
// checks GitHub Releases for updates, and shows project version and notices.
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import "BootSwitch.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static NSString *const kPrefShowCpu    = @"ShowCPU";
static NSString *const kPrefShowMemory = @"ShowMemory";
static NSString *const kPrefShowPower  = @"ShowPower";

static NSString *const kIdentityVersionPath = @"/Library/Application Support/onepluspad-2pro-macos/VERSION";
static NSString *const kIdentityNoticePath  = @"/Library/Application Support/onepluspad-2pro-macos/NOTICE";
static NSString *const kProjectURLString    = @"https://github.com/yzddmr6/onepluspad-2pro-macos";

static NSString *L(NSString *key) {
    return NSLocalizedString(key, nil);
}

static NSString *readInstalledCommit(void) {
    NSString *text = [NSString stringWithContentsOfFile:kIdentityVersionPath
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
    if (!text) return nil;
    for (NSString *rawLine in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *line = [rawLine stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([line hasPrefix:@"commit="]) {
            NSString *val = [line substringFromIndex:7];
            if (val.length > 7) val = [val substringToIndex:7];
            return val.length > 0 ? val : nil;
        }
    }
    return nil;
}

// From the version numbers and kern.osversion: operatingSystemVersionString is localised prose.
static NSString *formattedMacOSVersion(void) {
    NSOperatingSystemVersion v = [NSProcessInfo processInfo].operatingSystemVersion;
    NSString *num = v.patchVersion
        ? [NSString stringWithFormat:@"%ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"%ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    char build[32];
    size_t len = sizeof(build);
    if (sysctlbyname("kern.osversion", build, &len, NULL, 0) != 0) return [@"macOS " stringByAppendingString:num];
    return [NSString stringWithFormat:@"macOS %@ (%s)", num, build];
}

static NSString *formatBytes(uint64_t bytes) {
    if (bytes == 0) return @"0 B";
    static const double kKiB = 1024.0;
    static const double kMiB = 1024.0 * 1024.0;
    static const double kGiB = 1024.0 * 1024.0 * 1024.0;
    if ((double)bytes >= kGiB) {
        double gb = (double)bytes / kGiB;
        if (fabs(gb - round(gb)) < 0.05 && gb >= 10.0) {
            return [NSString stringWithFormat:@"%.0f GB", gb];
        }
        return [NSString stringWithFormat:@"%.1f GB", gb];
    }
    if ((double)bytes >= kMiB) {
        return [NSString stringWithFormat:@"%.0f MB", (double)bytes / kMiB];
    }
    if ((double)bytes >= kKiB) {
        return [NSString stringWithFormat:@"%.0f KB", (double)bytes / kKiB];
    }
    return [NSString stringWithFormat:@"%llu B", (unsigned long long)bytes];
}

static NSString *formatTimeMinutes(unsigned minutes, BOOL toFull) {
    if (minutes == 0 || minutes >= 65535) return nil;
    unsigned h = minutes / 60;
    unsigned m = minutes % 60;
    if (h == 0) {
        return [NSString stringWithFormat:L(toFull ? @"power.timeToFullMin" : @"power.timeToEmptyMin"), m];
    }
    if (m == 0) {
        return [NSString stringWithFormat:L(toFull ? @"power.timeToFullHrExact" : @"power.timeToEmptyHrExact"), h];
    }
    return [NSString stringWithFormat:L(toFull ? @"power.timeToFullHr" : @"power.timeToEmptyHr"), h, m];
}

static NSString *localizedThermalState(NSProcessInfoThermalState state) {
    switch (state) {
        case NSProcessInfoThermalStateNominal:  return L(@"thermal.nominal");
        case NSProcessInfoThermalStateFair:     return L(@"thermal.fair");
        case NSProcessInfoThermalStateSerious:  return L(@"thermal.serious");
        case NSProcessInfoThermalStateCritical: return L(@"thermal.critical");
    }
    return L(@"thermal.nominal");
}

static NSString *localizedPressure(int level) {
    if (level >= 4) return L(@"mem.pressure.critical");
    if (level >= 2) return L(@"mem.pressure.warn");
    return L(@"mem.pressure.normal");
}

static NSString *localizedTargetName(NSString *target) {
    NSString *lower = target.lowercaseString;
    if ([lower isEqualToString:@"linux"] || [lower isEqualToString:@"ubuntu"]) return L(@"switch.target.linux");
    if ([lower isEqualToString:@"android"]) return L(@"switch.target.android");
    if ([lower isEqualToString:@"macos"]) return L(@"switch.target.macos");
    if ([lower isEqualToString:@"menu"]) return L(@"switch.target.menu");
    return target;
}

static NSAttributedString *styledPrimaryRow(NSString *text) {
    NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
    ps.tabStops = @[
        [[NSTextTab alloc] initWithTextAlignment:NSTextAlignmentLeft location:64.0 options:@{}],
    ];
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:13.0 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: ps,
    };
    return [[NSAttributedString alloc] initWithString:text attributes:attrs];
}

static NSAttributedString *styledDetailRow(NSString *text) {
    NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
    ps.firstLineHeadIndent = 12.0;
    ps.headIndent = 12.0;
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:12.0 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor secondaryLabelColor],
        NSParagraphStyleAttributeName: ps,
    };
    return [[NSAttributedString alloc] initWithString:text attributes:attrs];
}

static NSAttributedString *styledInfoRow(NSString *text) {
    NSDictionary *attrs = @{
        NSFontAttributeName: [NSFont systemFontOfSize:12.0 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor secondaryLabelColor],
    };
    return [[NSAttributedString alloc] initWithString:text attributes:attrs];
}

static void limitedPowerCallback(void *context);

@interface ErhaiStatusApp : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSMenu *menu;
@end

@implementation ErhaiStatusApp {
    ErhaiMetricsCollector *_metrics;
    ErhaiUpdateController *_updater;
    NSString *_appVersion;
    NSString *_commitShort;

    ErhaiCpuSample _cpu;
    ErhaiMemSample _mem;
    ErhaiMenuDetails _details;
    ErhaiPowerSample _power;
    NSProcessInfoThermalState _thermalState;

    BOOL _showCpu;
    BOOL _showMemory;
    BOOL _showPower;
    NSString *_lastTitleSignature;

    BOOL _menuOpen;
    BOOL _screenAsleep;
    BOOL _sessionActive;
    NSTimer *_idleTimer;
    NSTimer *_menuTimer;
    CFRunLoopSourceRef _limitedPowerSource;

    NSFont *_barFont;
    NSImage *_cpuIcon;
    NSImage *_memIcon;
    NSImage *_boltIcon;

    NSMenuItem *_cpuHeaderItem;
    NSMenuItem *_cpuUsageItem;
    NSMenuItem *_cpuDetailItem;
    NSMenuItem *_memHeaderItem;
    NSMenuItem *_memDetailItem;
    NSMenuItem *_powerHeaderItem;
    NSMenuItem *_powerAdapterItem;
    NSMenuItem *_powerInputItem;
    NSMenuItem *_powerBatteryItem;
    NSMenuItem *_thermalItem;

    NSMenuItem *_switchSepItem;
    NSMenuItem *_ubuntuItem;
    NSMenuItem *_androidItem;
    NSMenuItem *_pendingItem;

    NSMenuItem *_versionItem;
    NSMenuItem *_updateItem;
    NSMenuItem *_changelogItem;
    NSMenuItem *_aboutItem;

    NSMenuItem *_dispCpuItem;
    NSMenuItem *_dispMemItem;
    NSMenuItem *_dispPowerItem;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    [defaults registerDefaults:@{
        kPrefShowCpu: @YES,
        kPrefShowMemory: @YES,
        kPrefShowPower: @YES,
    }];
    _showCpu = [defaults boolForKey:kPrefShowCpu];
    _showMemory = [defaults boolForKey:kPrefShowMemory];
    _showPower = [defaults boolForKey:kPrefShowPower];
    // Read, not assumed: launchd may start the agent with the screens asleep or the session switched out.
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    _sessionActive = [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue];
    _screenAsleep = CGDisplayIsAsleep(CGMainDisplayID());

    _metrics = [[ErhaiMetricsCollector alloc] init];
    _appVersion = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0.0.0";
    _commitShort = readInstalledCommit();
    _thermalState = [NSProcessInfo processInfo].thermalState;

    _updater = [[ErhaiUpdateController alloc] initWithCurrentVersion:_appVersion];
    __weak typeof(self) weakSelf = self;
    _updater.onStateChange = ^{
        [weakSelf refreshUpdateItem];
    };

    // The app's icon in its alerts and About panel; a template symbol would vanish on a dark alert.
    NSImageSymbolConfiguration *iconCfg = [[NSImageSymbolConfiguration configurationWithPointSize:64.0
                                                                                           weight:NSFontWeightRegular]
        configurationByApplyingConfiguration:[NSImageSymbolConfiguration
                                                 configurationWithHierarchicalColor:[NSColor controlAccentColor]]];
    NSApp.applicationIconImage = [[NSImage imageWithSystemSymbolName:@"gauge.with.dots.needle.33percent"
                                            accessibilityDescription:nil] imageWithSymbolConfiguration:iconCfg];

    [self prepareBarResources];
    [self buildStatusMenu];

    NSNotificationCenter *ws = [NSWorkspace sharedWorkspace].notificationCenter;
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onWillSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onDidWake:) name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionBecome:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoThermalStateDidChangeNotification
                                               object:nil];

    // Baseline sample so the first title shows memory and power immediately.
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _power = [_metrics readPowerFull:NO];
    [self updateStatusTitle];
    [self updateActiveSubscriptions];

    if ([defaults boolForKey:@"OpenMenuAtLaunch"]) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self.statusItem.button performClick:nil];
        });
    }
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self stopAllTimersAndPowerSources];
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)prepareBarResources {
    CGFloat barSize = [NSFont menuBarFontOfSize:0].pointSize;
    _barFont = [NSFont monospacedDigitSystemFontOfSize:barSize weight:NSFontWeightRegular];
    // The menu bar's own size, as the system's status items draw their symbols.
    NSImageSymbolConfiguration *symCfg =
        [NSImageSymbolConfiguration configurationWithPointSize:barSize
                                                        weight:NSFontWeightRegular
                                                         scale:NSImageSymbolScaleMedium];
    _cpuIcon = [[NSImage imageWithSystemSymbolName:@"cpu" accessibilityDescription:@"CPU"]
                imageWithSymbolConfiguration:symCfg];
    _cpuIcon.template = YES;
    _memIcon = [[NSImage imageWithSystemSymbolName:@"memorychip" accessibilityDescription:@"Memory"]
                imageWithSymbolConfiguration:symCfg];
    _memIcon.template = YES;
    _boltIcon = [[NSImage imageWithSystemSymbolName:@"bolt" accessibilityDescription:@"Power"]
                 imageWithSymbolConfiguration:symCfg];
    _boltIcon.template = YES;
}

- (NSMenuItem *)makeInfoItem {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:@"" action:NULL keyEquivalent:@""];
    item.enabled = NO;
    return item;
}

- (void)buildStatusMenu {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.menu = [[NSMenu alloc] initWithTitle:@""];
    self.menu.autoenablesItems = NO;
    self.menu.delegate = self;

    _cpuHeaderItem = [self makeInfoItem];
    _cpuUsageItem = [self makeInfoItem];
    _cpuDetailItem = [self makeInfoItem];
    _memHeaderItem = [self makeInfoItem];
    _memDetailItem = [self makeInfoItem];
    _powerHeaderItem = [self makeInfoItem];
    _powerAdapterItem = [self makeInfoItem];
    _powerInputItem = [self makeInfoItem];
    _powerBatteryItem = [self makeInfoItem];
    _thermalItem = [self makeInfoItem];

    [self.menu addItem:_cpuHeaderItem];
    [self.menu addItem:_cpuUsageItem];
    [self.menu addItem:_cpuDetailItem];
    [self.menu addItem:_memHeaderItem];
    [self.menu addItem:_memDetailItem];
    [self.menu addItem:_powerHeaderItem];
    [self.menu addItem:_powerAdapterItem];
    [self.menu addItem:_powerInputItem];
    [self.menu addItem:_powerBatteryItem];
    [self.menu addItem:_thermalItem];

    _switchSepItem = [NSMenuItem separatorItem];
    [self.menu addItem:_switchSepItem];

    _ubuntuItem = [[NSMenuItem alloc] initWithTitle:L(@"switch.ubuntu")
                                             action:@selector(switchToUbuntu:)
                                      keyEquivalent:@""];
    _ubuntuItem.target = self;
    [self.menu addItem:_ubuntuItem];

    _androidItem = [[NSMenuItem alloc] initWithTitle:L(@"switch.android")
                                              action:@selector(switchToAndroid:)
                                       keyEquivalent:@""];
    _androidItem.target = self;
    [self.menu addItem:_androidItem];

    _pendingItem = [[NSMenuItem alloc] initWithTitle:@""
                                              action:@selector(cancelPendingSwitch:)
                                       keyEquivalent:@""];
    _pendingItem.target = self;
    _pendingItem.hidden = YES;
    [self.menu addItem:_pendingItem];

    [self.menu addItem:[NSMenuItem separatorItem]];

    NSString *verStr = _commitShort
        ? [NSString stringWithFormat:@"onepluspad-2pro-macos %@ (%@) · %@",
           _appVersion, _commitShort, formattedMacOSVersion()]
        : [NSString stringWithFormat:@"onepluspad-2pro-macos %@ · %@",
           _appVersion, formattedMacOSVersion()];
    _versionItem = [self makeInfoItem];
    _versionItem.attributedTitle = styledInfoRow(verStr);
    [self.menu addItem:_versionItem];

    _updateItem = [[NSMenuItem alloc] initWithTitle:L(@"update.check")
                                             action:@selector(handleUpdateAction:)
                                      keyEquivalent:@""];
    _updateItem.target = self;
    [self.menu addItem:_updateItem];

    _changelogItem = [[NSMenuItem alloc] initWithTitle:L(@"update.changelog")
                                                action:@selector(showChangelog:)
                                         keyEquivalent:@""];
    _changelogItem.target = self;
    [self.menu addItem:_changelogItem];

    _aboutItem = [[NSMenuItem alloc] initWithTitle:L(@"about.menu")
                                            action:@selector(showAbout:)
                                     keyEquivalent:@""];
    _aboutItem.target = self;
    [self.menu addItem:_aboutItem];

    [self.menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *displayParent = [[NSMenuItem alloc] initWithTitle:L(@"display.menu")
                                                           action:NULL
                                                    keyEquivalent:@""];
    NSMenu *displaySub = [[NSMenu alloc] initWithTitle:L(@"display.menu")];
    displaySub.autoenablesItems = NO;

    _dispCpuItem = [[NSMenuItem alloc] initWithTitle:L(@"display.cpu")
                                              action:@selector(toggleDisplayCpu:)
                                       keyEquivalent:@""];
    _dispCpuItem.target = self;
    _dispCpuItem.state = _showCpu ? NSControlStateValueOn : NSControlStateValueOff;
    [displaySub addItem:_dispCpuItem];

    _dispMemItem = [[NSMenuItem alloc] initWithTitle:L(@"display.memory")
                                              action:@selector(toggleDisplayMemory:)
                                       keyEquivalent:@""];
    _dispMemItem.target = self;
    _dispMemItem.state = _showMemory ? NSControlStateValueOn : NSControlStateValueOff;
    [displaySub addItem:_dispMemItem];

    _dispPowerItem = [[NSMenuItem alloc] initWithTitle:L(@"display.power")
                                                action:@selector(toggleDisplayPower:)
                                         keyEquivalent:@""];
    _dispPowerItem.target = self;
    _dispPowerItem.state = _showPower ? NSControlStateValueOn : NSControlStateValueOff;
    [displaySub addItem:_dispPowerItem];

    displayParent.submenu = displaySub;
    [self.menu addItem:displayParent];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:L(@"app.quit")
                                                      action:@selector(quitApp:)
                                               keyEquivalent:@"q"];
    quitItem.target = self;
    [self.menu addItem:quitItem];

    self.statusItem.menu = self.menu;
}

#pragma mark - Timers, Power Sources, and Workspace Sleep Lifecycle

- (BOOL)isSuspended {
    return _screenAsleep || !_sessionActive;
}

- (void)attachLimitedPowerSource {
    if (_limitedPowerSource) return;
    _limitedPowerSource = IOPSCreateLimitedPowerNotification(limitedPowerCallback, (__bridge void *)self);
    if (_limitedPowerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    }
}

- (void)detachLimitedPowerSource {
    if (!_limitedPowerSource) return;
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    CFRelease(_limitedPowerSource);
    _limitedPowerSource = NULL;
}

- (void)updatePowerSubscriptions {
    if ([self isSuspended]) [self detachLimitedPowerSource];
    else [self attachLimitedPowerSource];
}

- (void)stopAllTimersAndPowerSources {
    [_idleTimer invalidate];
    _idleTimer = nil;
    [_menuTimer invalidate];
    _menuTimer = nil;
    [self detachLimitedPowerSource];
}

- (void)updateActiveSubscriptions {
    if ([self isSuspended]) {
        [self stopAllTimersAndPowerSources];
        return;
    }
    BOOL needIdleTimer = _showCpu || _showMemory || (_showPower && _power.online);
    if (needIdleTimer && !_idleTimer) {
        _idleTimer = [NSTimer timerWithTimeInterval:2.0
                                             target:self
                                           selector:@selector(tickIdle:)
                                           userInfo:nil
                                            repeats:YES];
        _idleTimer.tolerance = 0.5;
        [[NSRunLoop mainRunLoop] addTimer:_idleTimer forMode:NSDefaultRunLoopMode];
    } else if (!needIdleTimer && _idleTimer) {
        [_idleTimer invalidate];
        _idleTimer = nil;
    }
    [self updatePowerSubscriptions];
}

- (void)onScreenSleep:(NSNotification *)n { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onWillSleep:(NSNotification *)n   { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onScreenWake:(NSNotification *)n  { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onDidWake:(NSNotification *)n     { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onSessionResign:(NSNotification *)n { (void)n; _sessionActive = NO; [self updateActiveSubscriptions]; }
- (void)onSessionBecome:(NSNotification *)n { (void)n; _sessionActive = YES; [self resumeAfterWake]; }

- (void)resumeAfterWake {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_menuOpen];
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    [self updateStatusTitle];
    [self updateActiveSubscriptions];
    if (_menuOpen) {
        _details = [_metrics sampleMenuDetails];
        [self refreshMenuRows];
    }
}

- (void)onThermalChange:(NSNotification *)n {
    (void)n;
    _thermalState = [NSProcessInfo processInfo].thermalState;
    if (_menuOpen) {
        [self refreshThermalRow];
    }
}

- (void)handleLimitedPowerEvent {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_menuOpen];
    [self updateActiveSubscriptions];
    [self updateStatusTitle];
    if (_menuOpen) [self refreshPowerRows];
}

- (void)tickIdle:(NSTimer *)timer {
    (void)timer;
    if ([self isSuspended] || _menuOpen) return;
    if (_showCpu) _cpu = [_metrics sampleCpu];
    if (_showMemory) _mem = [_metrics sampleMemory];
    if (_showPower && _power.online) _power = [_metrics readPowerFull:NO];
    [self updateStatusTitle];
}

- (void)tickMenuOpen:(NSTimer *)timer {
    (void)timer;
    if (!_menuOpen || [self isSuspended]) return;
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _details = [_metrics sampleMenuDetails];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self updateStatusTitle];
    [self refreshMenuRows];
}

#pragma mark - Status Bar Title

- (void)appendSymbol:(NSImage *)icon text:(NSString *)text to:(NSMutableAttributedString *)out {
    if (out.length > 0) {
        [out appendAttributedString:[[NSAttributedString alloc] initWithString:@"  "
                                                                    attributes:@{NSFontAttributeName: _barFont}]];
    }
    if (icon) {
        NSTextAttachment *att = [[NSTextAttachment alloc] init];
        att.image = icon;
        NSSize sz = icon.size;
        CGFloat y = round((_barFont.capHeight - sz.height) * 0.5);
        att.bounds = NSMakeRect(0, y, sz.width, sz.height);
        [out appendAttributedString:[NSAttributedString attributedStringWithAttachment:att]];
        if (text.length > 0) {
            [out appendAttributedString:[[NSAttributedString alloc] initWithString:@" "
                                                                        attributes:@{NSFontAttributeName: _barFont}]];
        }
    }
    if (text.length > 0) {
        [out appendAttributedString:[[NSAttributedString alloc] initWithString:text
                                                                    attributes:@{NSFontAttributeName: _barFont}]];
    }
}

- (void)updateStatusTitle {
    int cpuPct = _cpu.valid ? (int)llround(_cpu.totalPercent) : -1;
    int memPct = _mem.valid ? (int)llround(_mem.usedPercent) : -1;
    BOOL showPowerNow = _showPower && _power.online;
    // Tenths of a watt: a computer port gives 2-3 W, where whole watts say little.
    int deciwatts = showPowerNow ? (int)llround((double)_power.systemPowerInMw / 100.0) : -1;

    NSString *sig = [NSString stringWithFormat:@"C%d:%d|M%d:%d|P%d:%d",
                     _showCpu, cpuPct, _showMemory, memPct, showPowerNow, deciwatts];
    if ([sig isEqualToString:_lastTitleSignature]) return;
    _lastTitleSignature = sig;

    NSMutableAttributedString *title = [[NSMutableAttributedString alloc] init];
    if (_showCpu) {
        NSString *t = cpuPct >= 0 ? [NSString stringWithFormat:@"%d%%", cpuPct] : @"--";
        [self appendSymbol:_cpuIcon text:t to:title];
    }
    if (_showMemory) {
        NSString *t = memPct >= 0 ? [NSString stringWithFormat:@"%d%%", memPct] : @"--";
        [self appendSymbol:_memIcon text:t to:title];
    }
    if (showPowerNow) {
        NSString *t = deciwatts < 100 ? [NSString stringWithFormat:@"%.1f W", deciwatts / 10.0]
                                      : [NSString stringWithFormat:@"%d W", (deciwatts + 5) / 10];
        [self appendSymbol:_boltIcon text:t to:title];
    }
    if (title.length == 0) {
        [self appendSymbol:_cpuIcon text:@"" to:title];
    }
    self.statusItem.button.attributedTitle = title;
}

#pragma mark - NSMenuDelegate & Menu Rendering

- (void)menuWillOpen:(NSMenu *)menu {
    (void)menu;
    _menuOpen = YES;
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _details = [_metrics sampleMenuDetails];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;

    [self updateStatusTitle];
    [self refreshMenuRows];
    [self refreshSwitchItems];
    [self refreshUpdateItem];
    [self updatePowerSubscriptions];

    [_menuTimer invalidate];
    _menuTimer = [NSTimer timerWithTimeInterval:1.0
                                         target:self
                                       selector:@selector(tickMenuOpen:)
                                       userInfo:nil
                                        repeats:YES];
    _menuTimer.tolerance = 0.1;
    [[NSRunLoop mainRunLoop] addTimer:_menuTimer forMode:NSRunLoopCommonModes];

    [_updater checkIfDue];
}

- (void)menuDidClose:(NSMenu *)menu {
    (void)menu;
    _menuOpen = NO;
    [_menuTimer invalidate];
    _menuTimer = nil;
    [self updatePowerSubscriptions];
}

- (void)refreshMenuRows {
    // Each section: a "label<tab>value" header, then indented detail rows.
    NSMutableArray<NSString *> *usageParts = [NSMutableArray array];
    if (_cpu.valid) {
        _cpuHeaderItem.attributedTitle = styledPrimaryRow(
            [NSString stringWithFormat:L(@"cpu.header"), (int)llround(_cpu.totalPercent)]);
        [usageParts addObject:[NSString stringWithFormat:L(@"cpu.usage"),
                               (int)llround(_cpu.userPercent), (int)llround(_cpu.systemPercent)]];
    } else {
        _cpuHeaderItem.attributedTitle = styledPrimaryRow(L(@"cpu.headerUnknown"));
    }
    if (_details.loadValid) {
        [usageParts addObject:[NSString stringWithFormat:L(@"cpu.load"), _details.load1m]];
    }
    _cpuUsageItem.hidden = usageParts.count == 0;
    _cpuUsageItem.attributedTitle = styledDetailRow([usageParts componentsJoinedByString:@" · "]);

    NSMutableArray<NSString *> *cpuParts = [NSMutableArray array];
    for (unsigned i = 0; i < _details.clusterCount; ++i) {
        const ErhaiClusterInfo *c = &_details.clusters[i];
        if (!c->valid) continue;
        double ghz = (double)c->currentKhz / 1000000.0;
        if (c->cores > 0) {
            [cpuParts addObject:[NSString stringWithFormat:L(@"cpu.cluster"), c->cores, ghz]];
        } else {
            [cpuParts addObject:[NSString stringWithFormat:L(@"cpu.clusterNoCount"), ghz]];
        }
    }
    if (_details.cpuModeValid) {
        NSString *modeName = _details.cpuMode == 0 ? L(@"cpu.governor.boot")
            : (_details.cpuMode == 1 ? L(@"cpu.governor.fixed") : L(@"cpu.governor.auto"));
        [cpuParts addObject:[NSString stringWithFormat:L(@"cpu.governor"), modeName]];
    }
    if (cpuParts.count > 0) {
        _cpuDetailItem.hidden = NO;
        _cpuDetailItem.attributedTitle = styledDetailRow([cpuParts componentsJoinedByString:@" · "]);
    } else {
        _cpuDetailItem.hidden = YES;
    }

    _memHeaderItem.attributedTitle = styledPrimaryRow([NSString stringWithFormat:L(@"mem.header"),
                                                       formatBytes(_mem.usedBytes), formatBytes(_mem.totalBytes)]);
    NSString *compStr = formatBytes(_mem.compressedBytes);
    NSString *memLine = (_details.swapValid || _details.pressureValid)
        ? [NSString stringWithFormat:L(@"mem.detail"),
           localizedPressure(_details.pressureValid ? _details.pressureLevel : 1), compStr,
           formatBytes(_details.swapValid ? _details.swapUsedBytes : 0)]
        : [NSString stringWithFormat:L(@"mem.compressed"), compStr];
    _memDetailItem.attributedTitle = styledDetailRow(memLine);

    [self refreshPowerRows];
    [self refreshThermalRow];
}

- (void)refreshPowerRows {
    if (!_power.valid) {
        _powerHeaderItem.attributedTitle = styledPrimaryRow(L(@"power.header.unavailable"));
        _powerAdapterItem.hidden = YES;
        _powerInputItem.hidden = YES;
        _powerBatteryItem.hidden = YES;
        return;
    }

    NSString *hdrFmt;
    if (_power.charging) hdrFmt = L(@"power.header.charging");
    else if (_power.online && _power.fullyCharged) hdrFmt = L(@"power.header.full");
    else if (_power.online) hdrFmt = L(@"power.header.external");
    else hdrFmt = L(@"power.header.battery");
    _powerHeaderItem.attributedTitle = styledPrimaryRow([NSString stringWithFormat:hdrFmt, _power.percent]);

    if (_power.online && _power.adapterDescription[0] != '\0') {
        NSString *desc = [NSString stringWithUTF8String:_power.adapterDescription];
        NSString *line = _power.adapterWatts > 0
            ? [NSString stringWithFormat:L(@"power.adapterWithWatts"), desc, _power.adapterWatts]
            : desc;
        _powerAdapterItem.hidden = NO;
        _powerAdapterItem.attributedTitle = styledDetailRow(line);
    } else {
        _powerAdapterItem.hidden = YES;
    }

    if (_power.online) {
        double v = (double)_power.systemVoltageInMv / 1000.0;
        double a = (double)_power.systemCurrentInMa / 1000.0;
        double w = (double)_power.systemPowerInMw / 1000.0;
        _powerInputItem.hidden = NO;
        _powerInputItem.attributedTitle = styledDetailRow([NSString stringWithFormat:L(@"power.input"), v, a, w]);
    } else {
        _powerInputItem.hidden = YES;
    }

    NSMutableArray<NSString *> *battParts = [NSMutableArray array];
    double battW = (double)_power.batteryPowerMw / 1000.0;
    NSString *sign = battW > 0.05 ? @"+" : (battW < -0.05 ? @"-" : @"");
    [battParts addObject:[NSString stringWithFormat:L(@"power.battery"), sign, fabs(battW)]];
    [battParts addObject:[NSString stringWithFormat:L(@"power.systemLoad"), (double)_power.systemLoadMw / 1000.0]];

    NSString *timeStr = _power.charging
        ? formatTimeMinutes(_power.timeToFullMin, YES)
        : (!_power.online ? formatTimeMinutes(_power.timeToEmptyMin, NO) : nil);
    if (timeStr) [battParts addObject:timeStr];
    if (_power.temperatureValid) {
        [battParts addObject:[NSString stringWithFormat:L(@"power.temp"), _power.temperatureC]];
    }
    _powerBatteryItem.hidden = NO;
    _powerBatteryItem.attributedTitle = styledDetailRow([battParts componentsJoinedByString:@" · "]);
}

- (void)refreshThermalRow {
    NSString *line = [NSString stringWithFormat:L(@"thermal.line"), localizedThermalState(_thermalState)];
    _thermalItem.attributedTitle = styledDetailRow(line);
}

- (void)refreshSwitchItems {
    BOOL haveLinux = erhaiHaveLinux();
    BOOL haveAndroid = erhaiHaveAndroid();
    NSString *pending = erhaiPendingNext();

    _ubuntuItem.hidden = !haveLinux;
    _ubuntuItem.enabled = haveLinux;

    if (haveAndroid) {
        _androidItem.title = L(@"switch.android");
        _androidItem.action = @selector(switchToAndroid:);
        _androidItem.enabled = YES;
    } else {
        _androidItem.title = L(@"switch.androidNotInstalled");
        _androidItem.action = NULL;
        _androidItem.enabled = NO;
    }

    if (pending.length > 0) {
        _pendingItem.title = [NSString stringWithFormat:L(@"switch.pending"), localizedTargetName(pending)];
        _pendingItem.hidden = NO;
        _pendingItem.enabled = YES;
    } else {
        _pendingItem.hidden = YES;
    }
}

- (void)refreshUpdateItem {
    switch (_updater.state) {
        case ErhaiUpdateStateIdle:
            _updateItem.title = L(@"update.check");
            _updateItem.enabled = YES;
            break;
        case ErhaiUpdateStateChecking:
            _updateItem.title = L(@"update.checking");
            _updateItem.enabled = NO;
            break;
        case ErhaiUpdateStateUpToDate:
            _updateItem.title = L(@"update.upToDate");
            _updateItem.enabled = YES;
            break;
        case ErhaiUpdateStateAvailable:
            _updateItem.title = [NSString stringWithFormat:L(@"update.available"),
                                 _updater.latestAvailableVersion ?: @""];
            _updateItem.enabled = YES;
            break;
        case ErhaiUpdateStateFailed:
            _updateItem.title = L(@"update.failed");
            _updateItem.enabled = YES;
            break;
    }
}

#pragma mark - Actions

- (void)confirmAndSwitchTo:(NSString *)target {
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:L(@"switch.confirmTitle"), localizedTargetName(target)];
    alert.informativeText = L(@"switch.confirmBody");
    [alert addButtonWithTitle:L(@"switch.confirmButton")];
    [alert addButtonWithTitle:L(@"switch.cancelButton")];

    [NSApp activateIgnoringOtherApps:YES];
    if ([alert runModal] != NSAlertFirstButtonReturn) return;

    NSString *err = nil;
    if (!erhaiPerformSwitch(target, YES, &err)) {
        NSAlert *errAlert = [[NSAlert alloc] init];
        errAlert.alertStyle = NSAlertStyleWarning;
        errAlert.messageText = L(@"switch.errorTitle");
        errAlert.informativeText = err ?: @"";
        [errAlert runModal];
    }
}

- (void)switchToUbuntu:(id)sender  { (void)sender; [self confirmAndSwitchTo:@"linux"]; }
- (void)switchToAndroid:(id)sender { (void)sender; [self confirmAndSwitchTo:@"android"]; }

- (void)cancelPendingSwitch:(id)sender {
    (void)sender;
    NSString *err = nil;
    if (!erhaiPerformSwitch(@"none", NO, &err)) {
        NSAlert *errAlert = [[NSAlert alloc] init];
        errAlert.alertStyle = NSAlertStyleWarning;
        errAlert.messageText = L(@"switch.errorTitle");
        errAlert.informativeText = err ?: @"";
        [NSApp activateIgnoringOtherApps:YES];
        [errAlert runModal];
    }
}

- (void)handleUpdateAction:(id)sender {
    (void)sender;
    if (_updater.state == ErhaiUpdateStateAvailable) {
        [_updater showChangelogPanel];
    } else {
        [_updater checkNow];
    }
}

- (void)showChangelog:(id)sender {
    (void)sender;
    [_updater showChangelogPanel];
}

- (void)showAbout:(id)sender {
    (void)sender;
    NSMutableParagraphStyle *center = [[NSMutableParagraphStyle alloc] init];
    center.alignment = NSTextAlignmentCenter;
    center.lineSpacing = 3.0;
    NSDictionary *base = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: center,
    };

    NSMutableAttributedString *credits = [[NSMutableAttributedString alloc] init];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:
        [NSString stringWithFormat:@"%@\n%@\n", L(@"about.author"), L(@"about.license")] attributes:base]];

    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:L(@"about.project") attributes:base]];
    NSMutableDictionary *projLink = [base mutableCopy];
    projLink[NSLinkAttributeName] = [NSURL URLWithString:kProjectURLString];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:@"yzddmr6/onepluspad-2pro-macos\n"
                                                                    attributes:projLink]];

    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:L(@"about.notices") attributes:base]];
    NSMutableDictionary *noticeLink = [base mutableCopy];
    noticeLink[NSLinkAttributeName] = [NSURL fileURLWithPath:kIdentityNoticePath];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:kIdentityNoticePath
                                                                    attributes:noticeLink]];

    NSMutableDictionary<NSAboutPanelOptionKey, id> *opts = [NSMutableDictionary dictionary];
    opts[NSAboutPanelOptionApplicationName] = @"onepluspad-2pro-macos";
    opts[NSAboutPanelOptionApplicationVersion] = _appVersion;
    opts[NSAboutPanelOptionVersion] = _commitShort ?: @"";
    opts[NSAboutPanelOptionCredits] = credits;

    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:opts];
}

- (void)toggleDisplayCpu:(id)sender {
    (void)sender;
    _showCpu = !_showCpu;
    _dispCpuItem.state = _showCpu ? NSControlStateValueOn : NSControlStateValueOff;
    [[NSUserDefaults standardUserDefaults] setBool:_showCpu forKey:kPrefShowCpu];
    if (_showCpu) _cpu = [_metrics sampleCpu];
    [self updateActiveSubscriptions];
    [self updateStatusTitle];
}

- (void)toggleDisplayMemory:(id)sender {
    (void)sender;
    _showMemory = !_showMemory;
    _dispMemItem.state = _showMemory ? NSControlStateValueOn : NSControlStateValueOff;
    [[NSUserDefaults standardUserDefaults] setBool:_showMemory forKey:kPrefShowMemory];
    if (_showMemory) _mem = [_metrics sampleMemory];
    [self updateActiveSubscriptions];
    [self updateStatusTitle];
}

- (void)toggleDisplayPower:(id)sender {
    (void)sender;
    _showPower = !_showPower;
    _dispPowerItem.state = _showPower ? NSControlStateValueOn : NSControlStateValueOff;
    [[NSUserDefaults standardUserDefaults] setBool:_showPower forKey:kPrefShowPower];
    if (_showPower) _power = [_metrics readPowerFull:_menuOpen];
    [self updateActiveSubscriptions];
    [self updateStatusTitle];
}

- (void)quitApp:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

static void limitedPowerCallback(void *context) {
    ErhaiStatusApp *app = (__bridge ErhaiStatusApp *)context;
    [app handleLimitedPowerEvent];
}

static int runCliSwitch(int argc, const char *argv[]) {
    const char *target = NULL;
    BOOL noRestart = NO;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--switch") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                fprintf(stderr, "ErhaiStatus: --switch requires <linux|android|none>\n");
                return 2;
            }
            target = argv[++i];
        } else if (strcmp(argv[i], "--no-restart") == 0) {
            noRestart = YES;
        } else {
            fprintf(stderr, "ErhaiStatus: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!target) {
        fprintf(stderr, "ErhaiStatus: missing target for --switch\n");
        return 2;
    }
    NSString *err = nil;
    NSString *nsTarget = [NSString stringWithUTF8String:target];
    BOOL wantRestart = !noRestart && strcasecmp(target, "none") != 0;
    if (!erhaiPerformSwitch(nsTarget, wantRestart, &err)) {
        fprintf(stderr, "ErhaiStatus: %s\n", err ? err.UTF8String : "switch failed");
        return 1;
    }
    return 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--switch") == 0) {
                return runCliSwitch(argc, argv);
            }
        }
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        ErhaiStatusApp *delegate = [[ErhaiStatusApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
