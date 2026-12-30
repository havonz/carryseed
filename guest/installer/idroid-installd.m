// SPDX-License-Identifier: GPL-3.0-or-later

// The app installer: puts the apps the Android side unpacked from IPA files into iOS.
//
// The app (app/src/.../Installer.java) unpacks an IPA's Payload/ into the inbox,
// /private/var/mobile/Media/iDroidInbox/NAME (as NAME.part, renamed when whole), then writes
// a byte to the FIFO .wake there. This daemon waits on that FIFO and installs every whole
// entry of the inbox, oldest first; also when it starts, for what came while iOS was not
// running. Tracked jobs report to Android. Other senders see failures in an iOS alert.
// The host can also open installed apps through /dev/idroid-open-app, one bundle ID per line
// (and announce a new time zone with the line "-timezone", give the phone a position with
// "-location LATITUDE LONGITUDE ACCURACY" and take it away with "-location off", remove an
// app installed here with "-uninstall BUNDLE_ID", or restart SpringBoard with "-respring").
//
// How an app is installed: iOS 27's LaunchServices registers apps only for installd, and
// installd checks the signature an app came with (an IPA's own, or none, does not pass).
// What does: the bundle goes into a bundle container of containermanagerd's, the app gets
// its data container, and a rebuild of LaunchServices' database asks installd what is
// installed: it reports the bundles of its containers, ours too, and they are registered
// as user apps. Apps encrypted by the App Store (FairPlay) are refused: nothing here can
// decrypt them. Unsigned arm64 Mach-O binaries in the bundle are given an ad-hoc code
// signature (LC_CODE_SIGNATURE), because dyld refuses unsigned code even though ikernel
// accepts any signature. The main executables among them (the app's, its extensions') are
// signed—or re-signed if their existing signature lacks keychain entitlements—with a team
// and the entitlements that make TEAM.BUNDLE_ID their keychain access group: securityd
// refuses keychain calls from a client whose entitlements name no access group
// (errSecMissingEntitlement).
//
// It also tells the app when the Home Screen is up (SpringBoard has finished starting, its
// Apple logo boot screen gone): it writes kHomeReady, which the app watches (HomeReady.java)
// to end its boot animation. The app removes the file before it boots iOS.
#import <CoreFoundation/CoreFoundation.h>
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <stdatomic.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <notify.h>
#include <sys/stat.h>
#include <unistd.h>

extern int proc_pidpath(int pid, void* buffer, uint32_t buffersize);
extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void* buffer, int buffersize);
extern int proc_listpids(uint32_t type, uint32_t typeinfo, void* buffer, int buffersize);

#include "adhoc_sign.h"
#import "install_transaction.h"
#import "install_registration.h"
#import "jb_sync.h"
#import "network_check.h"
#include "pkg_spawn.h"

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)openApplicationWithBundleID:(NSString *)identifier;
- (BOOL)_LSPrivateRebuildApplicationDatabasesForSystemApps:(BOOL)system internal:(BOOL)internal user:(BOOL)user;
- (BOOL)openSensitiveURL:(NSURL*)url withOptions:(NSDictionary*)options;
- (BOOL)applicationIsInstalled:(NSString*)bundleID;
@end

@interface IDroidAXServer : NSObject
+ (instancetype)server;
- (BOOL)showControlCenter:(BOOL)show;
- (BOOL)showNotificationCenter:(BOOL)show;
@end

// CoreLocation's client of locationd's location simulation, what Xcode's "Simulate Location"
// drives on a phone through the developer service; locationd takes it from a client with
// com.apple.locationd.simulation. There is no GPS here: the host's position comes this way.
@interface CLSimulationManager : NSObject
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation *)location;
- (void)flush;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
@end

@interface MCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString*)ident createIfNecessary:(BOOL)create existed:(BOOL*)existed error:(NSError**)error;
- (BOOL)destroyContainerWithError:(NSError**)error;
@property(readonly) NSURL* url;
@end

// CFUserNotification is marked unavailable on iOS in the SDK's headers; iOS's CoreFoundation
// has it (SpringBoard shows the alerts): the same symbol under a name of our own.
extern SInt32 displayNotice(CFTimeInterval timeout, CFOptionFlags flags, CFURLRef iconURL,
                                                  CFURLRef soundURL, CFURLRef localizationURL, CFStringRef alertHeader,
                                                  CFStringRef alertMessage, CFStringRef defaultButtonTitle)
    __asm__("_CFUserNotificationDisplayNotice");

static NSString* const kTransactions = @"/private/var/mobile/Library/iDroidInstallTransactions";
static NSString* const kInbox = @"/private/var/mobile/Media/iDroidInbox";
// The packages (Sileo, opt-in): the apps registered from them, and the client Sileo's
// privileged helpers are replaced with (it asks the package service below).
static NSString* const kJBRegisteredApps = @"/private/var/idroid/jb-apps.plist";
static NSString* const kPkgClientBinary = @"/usr/libexec/idroid-pkgclient";
// (Not in /var/run, which the boot makes anew: the app watches the directory.)
static const char kHomeReady[] = "/private/var/idroid/home-ready";

// kHomeReady once SpringBoard says it has finished starting (written whole: the app sees it
// appear by its name).
static void watchHome(void) {
  static int token;
  notify_register_dispatch("com.apple.springboard.finishedstartup", &token,
                           dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(int t) {
    (void)t;
    mkdir("/private/var/idroid", 0755);
    char part[sizeof kHomeReady + 5];
    snprintf(part, sizeof part, "%s.part", kHomeReady);
    int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool written = fd >= 0 && write(fd, "1\n", 2) == 2;
    if (fd >= 0 && close(fd) != 0) written = false;
    if (!written || rename(part, kHomeReady) != 0)
      NSLog(@"%s: %s", kHomeReady, strerror(errno));
    else
      NSLog(@"the Home Screen is up");
  });
}

// An alert on the iOS screen (it does not wait for the OK).
static void alert(NSString* title, NSString* message) {
  NSLog(@"%@: %@", title, message);
  displayNotice(0, 0 /* plain alert */, NULL, NULL, NULL, (__bridge CFStringRef)title,
                (__bridge CFStringRef)message, CFSTR("OK"));
}

// What is wrong with the app's executable, or nil: no 64-bit ARM code, or code the App
// Store encrypted (LC_ENCRYPTION_INFO_64 with a cryptid).
static NSString* executableProblem(NSString* path) {
  NSData* d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
  if (d.length < sizeof(struct mach_header_64)) return @"Its executable is missing.";
  const uint8_t* base = (const uint8_t*)d.bytes;
  NSMutableArray<NSNumber*>* slices = [NSMutableArray array];  // offsets of arm64 Mach-Os
  uint32_t magic = *(const uint32_t*)base;
  if (magic == FAT_CIGAM) {
    uint32_t n = OSSwapBigToHostInt32(((const struct fat_header*)base)->nfat_arch);
    const struct fat_arch* a = (const struct fat_arch*)(base + sizeof(struct fat_header));
    for (uint32_t i = 0; i < n && (const uint8_t*)(a + i + 1) <= base + d.length; ++i)
      if ((cpu_type_t)OSSwapBigToHostInt32(a[i].cputype) == CPU_TYPE_ARM64) [slices addObject:@(OSSwapBigToHostInt32(a[i].offset))];
  } else if (magic == MH_MAGIC_64 && ((const struct mach_header_64*)base)->cputype == CPU_TYPE_ARM64) {
    [slices addObject:@0];
  }
  if (!slices.count) return @"It has no 64-bit ARM code.";
  for (NSNumber* o in slices) {
    uint64_t at = o.unsignedLongLongValue;
    if (at + sizeof(struct mach_header_64) > d.length) return @"Its executable is cut short.";
    const struct mach_header_64* mh = (const struct mach_header_64*)(base + at);
    uint64_t end = at + sizeof *mh + mh->sizeofcmds;
    if (end > d.length) return @"Its executable is cut short.";
    at += sizeof *mh;
    for (uint32_t i = 0; i < mh->ncmds && at + sizeof(struct encryption_info_command_64) <= end; ++i) {
      const struct load_command* lc = (const struct load_command*)(base + at);
      if (lc->cmdsize < sizeof *lc) break;
      if (lc->cmd == LC_ENCRYPTION_INFO_64 && ((const struct encryption_info_command_64*)lc)->cryptid)
        return @"It is encrypted by the App Store. Only decrypted IPA files can be installed.";
      at += lc->cmdsize;
    }
  }
  return nil;
}

static NSURL* container(NSString* cls, NSString* bundleID, NSError** err) {
  BOOL existed = NO;
  return [[NSClassFromString(cls) containerWithIdentifier:bundleID createIfNecessary:YES existed:&existed error:err] url];
}

// Android stores a job record before publishing the payload. Preserve alerts for
// older hosts and for files put into the inbox directly.
static BOOL trackedInstall(NSString* entry) {
  NSString* job = [@"/private/var/idroid/install-jobs" stringByAppendingPathComponent:entry.lastPathComponent];
  return regularMarker(job);
}

static BOOL installReceipt(NSString* entry, NSString* stage, NSString* detail) {
  NSString* dir = [kInbox stringByAppendingPathComponent:@".results"];
  if (mkdir(dir.fileSystemRepresentation, 0700) && errno != EEXIST) return NO;
  if (!realDirectory(dir)) return NO;
  NSString* file = [dir stringByAppendingPathComponent:entry.lastPathComponent];
  NSString* text = [NSString stringWithFormat:@"%@\n%@", stage, detail ?: @""];
  return [text writeToFile:file atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

// A crash after the receipt rename but before retiring the transaction leaves a completed job.
static BOOL completedInstall(NSString* entry) {
  NSString* dir = [kInbox stringByAppendingPathComponent:@".results"];
  NSString* file = [dir stringByAppendingPathComponent:entry.lastPathComponent];
  if (!realDirectory(dir) || !regularMarker(file)) return NO;
  int fd = open(file.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return NO;
  char buf[32] = {0};
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return NO;
  return !strncmp(buf, "installed\n", 10) || !strncmp(buf, "invalid\n", 8) ||
         !strncmp(buf, "failed\n", 7) || !strncmp(buf, "restored\n", 9);
}

// The team of the apps signed here, the prefix of their application identifiers and keychain
// access groups. Fixed, so that an app keeps its keychain items across updates.
static const char kSideloadTeam[] = "IDROIDAPPS";

// The Info.plist of the bundle directory `dir` if it has one with a CFBundleIdentifier
// (cached per directory), else nil.
static NSDictionary* bundleInfo(NSString* dir, NSMutableDictionary<NSString*, id>* cache) {
  id cached = cache[dir];
  if (cached) return [cached isKindOfClass:NSDictionary.class] ? (NSDictionary*)cached : nil;
  NSData* data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"Info.plist"]];
  NSDictionary* info = data ? [NSPropertyListSerialization propertyListWithData:data
                                                                        options:NSPropertyListImmutable
                                                                         format:NULL
                                                                          error:nil] : nil;
  id bid = [info isKindOfClass:NSDictionary.class] ? info[@"CFBundleIdentifier"] : nil;
  BOOL ok = [bid isKindOfClass:NSString.class] && ((NSString*)bid).length > 0;
  cache[dir] = ok ? info : NSNull.null;
  return ok ? info : nil;
}

// Ad-hoc signs the Mach-O at `path` if it is unsigned, or re-signs an app/appex main
// executable whose existing signature lacks keychain entitlements. Its signing identifier
// is its parent bundle's CFBundleIdentifier if an Info.plist sits beside it, otherwise its
// own name. The main executable of an app or app extension bundle gets the team and
// keychain entitlements. allowResign: NO leaves every signed binary as it is (the packages'
// apps and tools, which come signed with entitlements of their own).
static enum AdhocSignResult signBinary(NSString* path, NSMutableDictionary<NSString*, id>* cache,
                                         BOOL allowResign) {
  NSString* dir = path.stringByDeletingLastPathComponent;
  NSDictionary* info = bundleInfo(dir, cache);
  NSString* ident = info ? info[@"CFBundleIdentifier"] : path.lastPathComponent;
  id exe = info[@"CFBundleExecutable"];
  BOOL main = [exe isKindOfClass:NSString.class] && [exe isEqualToString:path.lastPathComponent] &&
              ([dir.pathExtension isEqualToString:@"app"] || [dir.pathExtension isEqualToString:@"appex"]);
  struct AdhocSignInfo sign = {ident.UTF8String, kSideloadTeam, NULL, 0, NULL, 0, !allowResign};
  uint8_t *xml = NULL, *der = NULL;
  if (main && !adhoc_app_entitlements(kSideloadTeam, ident.UTF8String, &xml, &sign.ents_xml_len, &der,
                                      &sign.ents_der_len))
    return ADHOC_SIGN_ERROR;
  sign.ents_xml = xml;
  sign.ents_der = der;
  enum AdhocSignResult result = adhoc_sign_file_info(path.fileSystemRepresentation, &sign);
  free(xml);
  free(der);
  if (main && result == ADHOC_SIGN_SIGNED)
    NSLog(@"%@: signed with the keychain access group %s.%@", path.lastPathComponent, kSideloadTeam, ident);
  return result;
}

// libproc (not in the iOS SDK's headers).
extern int proc_listallpids(void* buffer, int buffersize);
extern int proc_pidpath(int pid, void* buffer, uint32_t buffersize);

// Ends the processes running from an app's bundle container (the app and its extensions)
// before the bundle moves, as an iOS install or uninstall does: left running, an updated app
// would go on with the old build. dir: the container's resolved path.
static void endBundleProcesses(NSString* dir) {
  if (!dir.length) return;
  NSString* prefix = [dir stringByAppendingString:@"/"];
  static pid_t pids[8192];
  int n = proc_listallpids(pids, sizeof pids);
  int ended = 0;
  for (int i = 0; i < n && i < (int)(sizeof pids / sizeof pids[0]); ++i) {
    char path[PATH_MAX];
    if (pids[i] <= 1 || proc_pidpath(pids[i], path, sizeof path) <= 0) continue;
    NSString* p = @(path);
    if (([p hasPrefix:prefix] || [[@"/private" stringByAppendingString:p] hasPrefix:prefix]) && kill(pids[i], SIGKILL) == 0)
      ended++;
  }
  if (ended) {
    NSLog(@"%@: ended %d running process(es) of the app", dir.lastPathComponent, ended);
    usleep(200000);  // a moment for them to go
  }
}

// The rebuild itself, for when every container holds its copy (jb_sync.h's transaction).
static RegisterBundle const rebuildCopies = ^BOOL(NSString* ident, NSString* path, BOOL required, NSDictionary* info) {
  LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  NSDate* t0 = [NSDate date];
  BOOL rebuilt = [ws _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:NO user:NO];
  BOOL present = [ws applicationIsInstalled:ident];
  NSLog(@"%@ LaunchServices rebuilt=%d present=%d in %.1f s", ident, rebuilt, present, -t0.timeIntervalSinceNow);
  return rebuilt && (present ? path && registeredAt(ident, path, info) : !required);
};

static NSString* jbRoot;
static BOOL packagesEnabled;

static NSObject* installLock(void);

// The tracked apps the Home Screen can open, which is how it says it has taken an app in.
// Asked outside the installer's lock: the answer comes from SpringBoard.
static NSSet<NSString*>* jbAppsOnHomeScreen(void) {
  NSDictionary* tracked = installDictionary(kJBRegisteredApps);
  if (![tracked isKindOfClass:NSDictionary.class]) return [NSSet set];
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_LAZY);
  });
  Class cls = NSClassFromString(@"FBSSystemService");
  SEL shared = NSSelectorFromString(@"sharedService"), can = NSSelectorFromString(@"canOpenApplication:reason:");
  id service = [cls respondsToSelector:shared] ? ((id (*)(id, SEL))objc_msgSend)(cls, shared) : nil;
  if (![service respondsToSelector:can]) return [NSSet setWithArray:tracked.allKeys];  // no way to ask: do not wait
  NSMutableSet* known = [NSMutableSet set];
  for (NSString* ident in tracked) {
    long reason = 0;
    if (((BOOL (*)(id, SEL, id, long*))objc_msgSend)(service, can, ident, &reason)) [known addObject:ident];
  }
  return known;
}

// The packages' apps go back to running in place, a few seconds from now (jb_sync.h says why
// not at once) and each only once the Home Screen has it, unless something asks again in the
// meantime. An app the Home Screen does not take in within five minutes keeps running from
// its copy until the next synchronization. Under the installer's lock, as every other change
// to the containers is.
static _Atomic int jbLinkAsked;
static void linkJBAppsAfter(int mine, int tries, double seconds) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    if (mine != jbLinkAsked) return;
    NSSet* ready = jbAppsOnHomeScreen();
    NSUInteger waiting;
    @synchronized(installLock()) {
      if (mine != jbLinkAsked) return;
      waiting = jbLinkApps(kJBRegisteredApps, ready);
    }
    if (waiting && tries > 1) linkJBAppsAfter(mine, tries - 1, 3);
  });
}
static void linkJBAppsSoon(void) {
  if (!packagesEnabled || !jbRoot) return;
  linkJBAppsAfter(++jbLinkAsked, 100, 6);
}

// A rebuild from anywhere else (an IPA's install, an uninstall): a rebuild skips a link in a
// container, so the packages' apps that run in place get their copies back for it.
static RegisterBundle const rebuildRegistration = ^BOOL(NSString* ident, NSString* path, BOOL required, NSDictionary* info) {
  jbMaterializeApps(kJBRegisteredApps);
  BOOL ok = rebuildCopies(ident, path, required, info);
  linkJBAppsSoon();
  return ok;
};

static BOOL canRetireInstall(NSString* entry) {
  if (regularMarker([entry stringByAppendingPathComponent:@".committed"])) return YES;
  return absent([entry stringByAppendingPathComponent:@".previous"]) &&
         (absent([entry stringByAppendingPathComponent:@".install.plist"]) ||
          regularMarker([entry stringByAppendingPathComponent:@".rolled-back"]));
}

// Once the bundle is safe, retire the whole job in one rename. A crash while removing
// the old files must not turn half a journal into a new installation on the next boot.
static BOOL retireInstall(NSString* entry) {
  if (!canRetireInstall(entry)) return NO;
  NSString* trash = [kTransactions stringByAppendingPathComponent:
      [@".retired-" stringByAppendingString:NSUUID.UUID.UUIDString]];
  if (!moveAside(entry, trash)) return NO;
  [NSFileManager.defaultManager removeItemAtPath:trash error:nil];
  return YES;
}

static NSString* recoverInstall(NSString* entry, NSString** name, ReportInstall report) {
  NSString* path = [entry stringByAppendingPathComponent:@".install.plist"];
  NSDictionary* j = installDictionary(path);
  NSString* ident = j[@"id"];
  if (![ident isKindOfClass:NSString.class] || !ident.length) {
    report(@"recovery", nil);
    return @"Cannot read the installation journal.";
  }
  *name = ident;
  BOOL previous = [j[@"old"] isKindOfClass:NSString.class] && [j[@"old"] length] > 0;
  if (!regularMarker([entry stringByAppendingPathComponent:@".rolled-back"])) {
    report(@"restoring", nil);
    BOOL existed = NO;
    NSURL* dir = [[NSClassFromString(@"MCMAppContainer") containerWithIdentifier:ident
                      createIfNecessary:NO existed:&existed error:nil] url];
    BOOL ok = dir && restoreInstall(entry, j, dir.path, rebuildRegistration) && markInstall(entry, @".rolled-back");
    if (!ok) {
      report(@"recovery", nil);
      return @"Interrupted install. The installer will retry recovery on restart.";
    }
  }
  report(previous ? @"restored" : @"failed", nil);
  return previous ? @"Installation was interrupted. The previous app was restored." : @"Installation was interrupted.";
}

// Install or recover a claimed transaction. Only the daemon owns its journal and markers.
static NSString* installEntry(NSString* entry, NSString** name, NSSet* blocked, BOOL* deferred, ReportInstall report) {
  NSFileManager* fm = NSFileManager.defaultManager;
  if (regularMarker([entry stringByAppendingPathComponent:@".committed"])) return nil;
  if (!absent([entry stringByAppendingPathComponent:@".install.plist"]))
    return recoverInstall(entry, name, report);
  if (!absent([entry stringByAppendingPathComponent:@".previous"])) {
    report(@"recovery", nil);
    return @"Cannot recover the previous app without a journal.";
  }
  report(@"checking", nil);
  NSString* payload = [entry stringByAppendingPathComponent:@"input/Payload"];
  NSArray* apps = [[fm contentsOfDirectoryAtPath:payload error:nil]
      filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"pathExtension == 'app'"]];
  if (apps.count != 1 || !realDirectory(payload) || !appName(apps[0])) return @"The IPA file does not have one app in it.";
  NSString* app = [payload stringByAppendingPathComponent:apps[0]];
  if (!realDirectory(app)) return @"Invalid application directory.";
  *name = [apps[0] stringByDeletingPathExtension];
  NSError* why = nil;
  NSData* plist = [NSData dataWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"] options:0 error:&why];
  NSDictionary* info = plist ? [NSPropertyListSerialization propertyListWithData:plist options:NSPropertyListImmutable
                                                                         format:NULL error:&why] : nil;
  if (![info isKindOfClass:NSDictionary.class])
    return [NSString stringWithFormat:@"Its Info.plist cannot be read (%@).",
                                      why.localizedDescription ?: @"it is not a dictionary"];
  NSString* bundleID = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];
  if (![bundleID isKindOfClass:NSString.class] || !bundleID.length || ![exe isKindOfClass:NSString.class] ||
      !exe.length || ![exe isEqualToString:exe.lastPathComponent])
    return @"Its Info.plist has no bundle identifier or executable.";
  if ([blocked containsObject:bundleID]) {
    *deferred = YES;
    report(@"waiting", nil);
    return nil;
  }
  id shown = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"];
  if ([shown isKindOfClass:NSString.class]) *name = shown;
  NSString* problem = executableProblem([app stringByAppendingPathComponent:exe]);
  if (problem) return problem;
  chmod(app.fileSystemRepresentation, 0755);
  NSArray<NSString*>* entries = [[fm enumeratorAtPath:app] allObjects];
  NSMutableDictionary<NSString*, id>* infoCache = [NSMutableDictionary dictionary];
  infoCache[app] = info;
  unsigned signedCount = 0;
  NSString* signError = nil;
  for (NSString* rel in entries) {
    @autoreleasepool {
      NSString* full = [app stringByAppendingPathComponent:rel];
      chmod(full.fileSystemRepresentation, 0755);
      enum AdhocSignResult sr = signBinary(full, infoCache, YES);
      if (sr == ADHOC_SIGN_SIGNED) {
        ++signedCount;
      } else if (sr == ADHOC_SIGN_ERROR) {
        NSLog(@"%@: failed to ad-hoc sign %@", bundleID, rel);
        signError = [NSString stringWithFormat:@"Could not ad-hoc sign %@.", rel];
        break;
      }
    }
  }
  if (signError) return signError;
  if (signedCount > 0) NSLog(@"%@: ad-hoc signed %u unsigned Mach-O binaries", bundleID, signedCount);

  report(@"moving", nil);
  NSError* err = nil;
  NSURL* bundle = container(@"MCMAppContainer", bundleID, &err);
  if (!bundle || !container(@"MCMAppDataContainer", bundleID, &err))
    return [NSString stringWithFormat:@"No container for it: %@", err.localizedDescription];
  char resolvedBundle[PATH_MAX];
  if (realpath(bundle.path.fileSystemRepresentation, resolvedBundle)) endBundleProcesses(@(resolvedBundle));
  LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  return replaceIPA(kJBRegisteredApps, entry, bundle.path, bundleID, apps[0], [ws applicationIsInstalled:bundleID],
                    info, rebuildRegistration, report);
}

// The packages' root, found once at start (nil: there are none): rootless's /private/var/jb,
// or roothide's jbroot, /private/var/containers/Bundle/Application/.jbroot-<16 hex digits>
// (fwprep jb -roothide). rootless's tools see it as /var/jb; roothide's see it as /, and
// iOS's own root as /rootfs.
static NSString* jbRoot;
static BOOL jbRoothide;

// libroothide's rule for a jbroot's name: 16 upper-case hex digits whose low byte is the XOR
// of the other seven.
static BOOL jbrootName(NSString* name) {
  if (name.length != 24 || ![name hasPrefix:@".jbroot-"]) return NO;
  uint64_t v = 0;
  for (NSUInteger i = 8; i < 24; ++i) {
    unichar c = [name characterAtIndex:i];
    if (c >= '0' && c <= '9') v = v << 4 | (uint64_t)(c - '0');
    else if (c >= 'A' && c <= 'F') v = v << 4 | (uint64_t)(c - 'A' + 10);
    else return NO;
  }
  uint8_t x = 0;
  for (int k = 1; k < 8; ++k) x ^= (uint8_t)(v >> (8 * k));
  return x == (uint8_t)v;
}

static void findPackagesRoot(void) {
  if (realDirectory(@"/private/var/jb")) {
    jbRoot = @"/private/var/jb";
    return;
  }
  NSString* bundles = @"/private/var/containers/Bundle/Application";
  for (NSString* n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:bundles error:nil]) {
    NSString* p = [bundles stringByAppendingPathComponent:n];
    if (jbrootName(n) && realDirectory(p)) {
      jbRoot = p;
      jbRoothide = YES;
      return;
    }
  }
}

static NSString* jbPath(NSString* rel) { return [jbRoot stringByAppendingPathComponent:rel]; }

// The uicache stand-in: it wakes this daemon, which registers the packages' apps, and waits
// until it has (scan takes the request file away), for a minute or two at most. A package
// manager that goes on to LaunchServices itself once uicache returns (Irisin does) then finds
// the apps registered and leaves them; while the registration was still under way, its own
// attempt left the Home Screen without the app until it restarted. Only root can leave a
// request; anyone else's uicache wakes the daemon and returns. (fwprep writes the same, so
// that the two do not take turns rewriting it.)
static NSString* uicacheScript(void) {
  if (jbRoothide)
    return @"#!/bin/sh\n"
           "d=/rootfs/private/var/mobile/Media/iDroidInbox\n"
           "[ -p $d/.wake ] || exit 0\n"
           "r=$d/.uicache-$$\n"
           ": > $r 2>/dev/null || r=\n"
           "printf '1' > $d/.wake 2>/dev/null || true\n"
           "n=0\n"
           "while [ -n \"$r\" ] && [ -e $r ] && [ $n -lt 600 ]; do /usr/bin/sleep 0.2; n=$((n+1)); done\n"
           "[ -z \"$r\" ] || /usr/bin/rm -f $r\n"
           "exit 0\n";
  return @"#!/var/jb/bin/sh\n"
         "d=/private/var/mobile/Media/iDroidInbox\n"
         "[ -p $d/.wake ] || exit 0\n"
         "r=$d/.uicache-$$\n"
         ": > $r 2>/dev/null || r=\n"
         "printf '1' > $d/.wake 2>/dev/null || true\n"
         "n=0\n"
         "while [ -n \"$r\" ] && [ -e $r ] && [ $n -lt 600 ]; do /var/jb/usr/bin/sleep 0.2; n=$((n+1)); done\n"
         "[ -z \"$r\" ] || /var/jb/usr/bin/rm -f $r\n"
         "exit 0\n";
}

// The PATH the packages' tools run with.
static const char* packagesPath(void) {
  return jbRoothide ? "PATH=/usr/bin:/bin:/usr/sbin:/sbin:/rootfs/usr/bin:/rootfs/bin:/rootfs/usr/sbin:/rootfs/sbin"
                    : "PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin";
}

static void ensureManagedHelpers(void) {
  if (!jbRoot) return;
  NSMutableDictionary<NSString*, id>* cache = [NSMutableDictionary dictionary];
  JBSignBinary signFn = ^enum AdhocSignResult(NSString* p, NSMutableDictionary<NSString*, id>* c) {
    return signBinary(p, c, NO);
  };
  for (NSString* rel in @[ @"usr/bin/sbreload", @"usr/bin/ldrestart", @"usr/bin/launchctl", @"sbin/reboot" ]) {
    NSString* helper = jbPath(rel);
    if (realDirectory(helper.stringByDeletingLastPathComponent))
      (void)installPkgClientBinaryAt(helper, kPkgClientBinary, signFn, cache);
  }
  NSString* uicache = jbPath(@"usr/bin/uicache");
  if (realDirectory(uicache.stringByDeletingLastPathComponent)) {
    NSString* script = uicacheScript();
    NSString* cur = [NSString stringWithContentsOfFile:uicache encoding:NSUTF8StringEncoding error:nil];
    if (![cur isEqualToString:script])
      [script writeToFile:uicache atomically:YES encoding:NSUTF8StringEncoding error:nil];
    chmod(uicache.fileSystemRepresentation, 0755);
  }
  NSString* sileoSrc = jbPath(@"Applications/Sileo.app");
  if (realDirectory(sileoSrc))
    (void)installPkgClientBinaryAt([sileoSrc stringByAppendingPathComponent:@"giveMeRoot"],
                                   kPkgClientBinary, signFn, cache);
}

// Loads the packages' LaunchDaemons into launchd, once at start, as a jailbreak does at its
// own: this firmware's launchd reads jobs only from its cache, so a package's daemon (Irisin's
// irisind, which is what installs for it) would otherwise never run. The real launchctl
// (fwprep puts Procursus's at usr/libexec/idroid/launchctl) bootstraps each job that is not
// marked Disabled; one already loaded is refused by launchd, which changes nothing. Later a
// package's own maintainer scripts load and unload its job through the packages' launchctl.
static void loadJBDaemons(void) {
  if (!jbRoot) return;
  NSString* tool = jbPath(@"usr/libexec/idroid/launchctl");
  NSString* dir = jbPath(@"Library/LaunchDaemons");
  if (access(tool.fileSystemRepresentation, X_OK) != 0 || !realDirectory(dir)) return;
  NSArray* names = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil]
      sortedArrayUsingSelector:@selector(compare:)];
  for (NSString* name in names) {
    if (![name.pathExtension isEqualToString:@"plist"]) continue;
    NSString* job = [dir stringByAppendingPathComponent:name];
    struct stat st;
    // A job is root's own file: launchd would run what anyone else wrote there as root.
    if (lstat(job.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & (S_IWGRP | S_IWOTH)))
      continue;
    NSDictionary* plist = installDictionary(job);
    if (![plist isKindOfClass:NSDictionary.class] || [plist[@"Disabled"] isEqual:@YES]) continue;
    NSString* launchTool = tool;
    // A package may use @JBROOT@ for paths in a job launched by the system's
    // launchd. RootHide's root name is random and launchd does not share a
    // package tool's view of /. Keep the generated job outside the scan dir.
    NSArray* args = plist[@"ProgramArguments"];
    if ([args isKindOfClass:NSArray.class] &&
        [args.firstObject isKindOfClass:NSString.class] &&
        [args.firstObject containsString:@"@JBROOT@"]) {
      NSString* root = jbRoothide ? jbRoot : @"/var/jb";
      NSMutableDictionary* expanded = [plist mutableCopy];
      NSMutableArray* newArgs = [NSMutableArray arrayWithCapacity:args.count];
      for (id arg in args)
        [newArgs addObject:[arg isKindOfClass:NSString.class]
            ? [arg stringByReplacingOccurrencesOfString:@"@JBROOT@" withString:root] : arg];
      expanded[@"ProgramArguments"] = newArgs;
      for (NSString* key in @[@"StandardOutPath", @"StandardErrorPath"])
        if ([expanded[key] isKindOfClass:NSString.class])
          expanded[key] = [expanded[key] stringByReplacingOccurrencesOfString:@"@JBROOT@" withString:root];
      NSString* generatedDir = @"/private/var/idroid/package-jobs";
      [NSFileManager.defaultManager createDirectoryAtPath:generatedDir withIntermediateDirectories:YES
                                               attributes:@{NSFilePosixPermissions: @0755} error:nil];
      NSString* generated = [generatedDir stringByAppendingPathComponent:name];
      if (![expanded writeToFile:generated atomically:YES]) continue;
      chmod(generated.fileSystemRepresentation, 0644);
      if (jbRoothide) {
        // RootHide's launchctl expects the native iOS path through /rootfs;
        // Procursus's unpatched launchctl rejects jobs outside the jbroot.
        launchTool = jbPath(@"usr/bin/launchctl");
        job = [@"/rootfs" stringByAppendingString:generated];
      } else {
        job = generated;
      }
    }
    // The bootstrap's shshd asks a signing server for this device's firmware blobs, every
    // week. This is no device a blob could ever restore, and the identifiers it would send
    // are made up: the one job left out.
    if ([plist[@"Label"] isEqual:@"us.diatr.shshd"]) continue;
    char* argv[] = {(char*)launchTool.fileSystemRepresentation, "bootstrap", "system",
                    (char*)job.fileSystemRepresentation, NULL};
    char* envp[] = {(char*)packagesPath(), NULL};
    pid_t pid = 0;
    int status = 0;
    int rc = posix_spawn(&pid, argv[0], NULL, NULL, argv, envp);
    if (rc != 0) {
      NSLog(@"Package daemon %@ not loaded: %s", name, strerror(rc));
      continue;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    NSLog(@"Package daemon %@: launchctl bootstrap ended with %d", name,
          WIFEXITED(status) ? WEXITSTATUS(status) : -1);
  }
}

// kern.idroid.packages, read once before any worker starts (an older kernel: off).
static BOOL packagesEnabled;
static NSObject* installLock(void);

static NSString* uninstallApp(NSString* ident);

// With the packages gone (Settings > Packages > Remove: fwprep jb -remove deleted /var/jb or
// the jbroot before iOS started), uninstalls the apps registered from them, with their data,
// as "-uninstall" does. An app that is no longer there counts as removed; one that cannot be
// removed stays in the records for the next try.
static void removeJBApps(void) {
  if (absent(kJBRegisteredApps) || jbRoot) return;
  @synchronized(installLock()) {
    NSDictionary* tracked = installDictionary(kJBRegisteredApps);
    if (!tracked) {
      NSLog(@"JB apps: cannot read ownership records; nothing removed");
      return;
    }
    NSMutableDictionary* left = [NSMutableDictionary dictionary];
    for (NSString* ident in tracked) {
      NSString* why = uninstallApp(ident);
      if (!why || [why isEqual:@"It is not an app installed here."] ||
          [why isEqual:@"Its bundle container holds no app."]) {
        NSLog(@"JB app %@ removed with the packages%@", ident, why ? @" (already gone)" : @"");
      } else {
        NSLog(@"JB app %@ not removed: %@", ident, why);
        left[ident] = tracked[ident];
      }
    }
    if (left.count ? !saveJBOwners(kJBRegisteredApps, left)
                   : unlink(kJBRegisteredApps.fileSystemRepresentation) != 0)
      NSLog(@"JB apps: cannot update ownership records");
  }
}

// Registers the apps in the packages' Applications (and unregisters removed ones), under the
// installer's lock. Each then runs in place, from the packages' Applications (jb_sync.h).
static void registerJBApps(void) {
  if (!packagesEnabled || !jbRoot) {
    removeJBApps();
    return;
  }
  @synchronized(installLock()) {
    LSApplicationWorkspace* ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
    syncJailbreakAppsInPlace(
        jbPath(@"Applications"), kJBRegisteredApps, kPkgClientBinary,
        ^NSURL*(NSString* bundleID, NSError** err) {
          NSURL* b = container(@"MCMAppContainer", bundleID, err);
          if (!b || !container(@"MCMAppDataContainer", bundleID, err)) return nil;
          return b;
        },
        ^enum AdhocSignResult(NSString* binaryPath, NSMutableDictionary<NSString*, id>* infoCache) {
          // The packages' apps keep the signature they came with (their own entitlements).
          return signBinary(binaryPath, infoCache, NO);
        },
        rebuildCopies,
        ^BOOL(NSString* bundleID, NSString* expectedPath, NSDictionary* info) {
          return [ws applicationIsInstalled:bundleID] && registeredAt(bundleID, expectedPath, info);
        },
        jbRoothide ? jbRoot : nil);
  }
  linkJBAppsSoon();
}

// Preserve the original error across restarts, but never let a receipt skip journal recovery.
static NSString* installAndReport(NSString* entry, NSString** name, NSSet* blocked, BOOL* deferred) {
  BOOL tracked = trackedInstall(entry);
  if (tracked && completedInstall(entry) && canRetireInstall(entry)) return nil;
  __block NSString* stage = nil;
  ReportInstall report = ^(NSString* state, NSString* detail) {
    if ([state isEqual:stage]) return;
    stage = state;
    NSLog(@"%@ installation %@ %@", entry.lastPathComponent, state, detail ?: @"");
    if (tracked && ![state isEqual:@"restored"] && ![state isEqual:@"failed"] && ![state isEqual:@"recovery"])
      installReceipt(entry, state, detail);
  };
  NSString* why = installEntry(entry, name, blocked, deferred, report);
  if (!tracked || *deferred) return why;
  if (!why) stage = @"installed";
  else if ([stage isEqual:@"checking"]) stage = @"invalid";
  else if ([stage isEqual:@"moving"]) stage = @"failed";
  if (why) NSLog(@"Cannot install %@: %@", *name, why);
  // Fall back to the iOS alert when Android cannot see the failure.
  return installReceipt(entry, stage, why) ? nil : why;
}

static void processClaim(NSString* entry, NSMutableSet* blocked) {
  NSString* name = entry.lastPathComponent;
  BOOL deferred = NO;
  NSString* why = installAndReport(entry, &name, blocked, &deferred);
  if (deferred) return;
  if (!retireInstall(entry)) {
    NSString* journal = [entry stringByAppendingPathComponent:@".install.plist"];
    NSString* ident = installDictionary(journal)[@"id"];
    if ([ident isKindOfClass:NSString.class]) [blocked addObject:ident];
  }
  if (why) alert([NSString stringWithFormat:@"Cannot install “%@”", name], why);
}

// Installs and uninstalls never overlap: they share the bundle containers and LaunchServices.
static NSObject* installLock(void) {
  static NSObject* lock;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ lock = [NSObject new]; });
  return lock;
}

// Gives an emptied data container back the folders containermanagerd makes in a new one,
// owned by mobile as the app expects.
static BOOL emptyDataContainer(NSString* dir) {
  NSFileManager* fm = NSFileManager.defaultManager;
  for (NSString* name in [fm contentsOfDirectoryAtPath:dir error:nil]) {
    if ([name hasPrefix:@".com.apple.mobile_container_manager"]) continue;
    if (![fm removeItemAtPath:[dir stringByAppendingPathComponent:name] error:nil]) return NO;
  }
  for (NSString* sub in @[@"Documents", @"Library", @"Library/Caches", @"Library/Preferences", @"SystemData", @"tmp"]) {
    NSString* path = [dir stringByAppendingPathComponent:sub];
    if (mkdir(path.fileSystemRepresentation, 0755) != 0 || chown(path.fileSystemRepresentation, 501, 501) != 0)
      return NO;
  }
  return YES;
}

// "-uninstall BUNDLE_ID": an app this daemon installed, one in a bundle container of
// containermanagerd's (never a system app). Its .app leaves the container, LaunchServices
// forgets it in the same rebuild that registers apps (the app goes back if it does not),
// and its data container goes, or is emptied where containermanagerd cannot destroy it.
static NSString* uninstallAppCopy(NSString* ident);

static NSString* uninstallApp(NSString* ident) {
  // A package's app that runs in place: its processes are the package's files', and its
  // container gets the copy back, which is what the uninstall below knows how to remove.
  NSString *container = nil, *source = nil, *app = nil;
  extractTrackedJBEntry(installDictionary(kJBRegisteredApps)[ident], nil, &container, &source, &app);
  char real[PATH_MAX];
  if (source.length && realpath(source.fileSystemRepresentation, real)) endBundleProcesses(@(real));
  jbMaterializeApps(kJBRegisteredApps);
  NSString* why = uninstallAppCopy(ident);
  linkJBAppsSoon();
  return why;
}

static NSString* uninstallAppCopy(NSString* ident) {
  BOOL existed = NO;
  MCMContainer* bundle = [NSClassFromString(@"MCMAppContainer") containerWithIdentifier:ident
                             createIfNecessary:NO existed:&existed error:nil];
  // realpath, not stringByResolvingSymlinksInPath, which drops the leading /private.
  char resolved[PATH_MAX];
  NSString* dir = bundle.url.path && realpath(bundle.url.path.fileSystemRepresentation, resolved)
                      ? @(resolved) : nil;
  if (!existed || ![dir hasPrefix:@"/private/var/containers/Bundle/Application/"] || !realDirectory(dir))
    return @"It is not an app installed here.";
  NSString* app = nil;
  for (NSString* file in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil]) {
    if (!appName(file) || !realDirectory([dir stringByAppendingPathComponent:file])) continue;
    if (app) return @"Unexpected contents in the bundle container.";
    app = file;
  }
  if (!app) return @"Its bundle container holds no app.";
  if (mkdir(kTransactions.fileSystemRepresentation, 0700) != 0 && errno != EEXIST) return @"No room to set it aside.";
  endBundleProcesses(dir);
  NSString* from = [dir stringByAppendingPathComponent:app];
  NSString* aside = [kTransactions stringByAppendingPathComponent:
      [@".retired-" stringByAppendingString:NSUUID.UUID.UUIDString]];
  if (!moveAside(from, aside)) return @"Cannot move the app out of its container.";
  if (!rebuildRegistration(ident, nil, NO, nil)) {
    BOOL back = moveAside(aside, from);
    NSDictionary* info = installDictionary([from stringByAppendingPathComponent:@"Info.plist"]);
    if (back) rebuildRegistration(ident, from, YES, info);
    return back ? @"LaunchServices did not forget it; it stays installed." : @"LaunchServices did not forget it.";
  }
  [NSFileManager.defaultManager removeItemAtPath:aside error:nil];
  MCMContainer* data = [NSClassFromString(@"MCMAppDataContainer") containerWithIdentifier:ident
                           createIfNecessary:NO existed:&existed error:nil];
  if (existed && data) {
    NSError* why = nil;
    BOOL destroyed = [data respondsToSelector:@selector(destroyContainerWithError:)] &&
                     [data destroyContainerWithError:&why];
    if (!destroyed) {
      NSLog(@"%@: data container not destroyed (%@); emptying it", ident, why.localizedDescription ?: @"no API");
      if (!emptyDataContainer(data.url.path)) return @"The app is gone, but its data could not all be removed.";
    }
  }
  return nil;
}

static void scan(void) {
  NSFileManager* fm = NSFileManager.defaultManager;
  // The uicache stand-ins waiting for this scan, each with a request file of its own.
  NSArray* asked = [[fm contentsOfDirectoryAtPath:kInbox error:nil]
      filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF BEGINSWITH '.uicache-'"]];
  if (mkdir(kTransactions.fileSystemRepresentation, 0700) != 0 && errno != EEXIST) return;
  if (!realDirectory(kTransactions)) return;
  NSMutableSet* blocked = [NSMutableSet set];
  NSMutableArray* ready = [NSMutableArray array];
  NSArray* claims = [fm contentsOfDirectoryAtPath:kTransactions error:nil];
  if (!claims) return;
  for (NSString* n in [claims sortedArrayUsingSelector:@selector(compare:)]) {
    NSString* entry = [kTransactions stringByAppendingPathComponent:n];
    if (!realDirectory(entry)) continue;
    if ([n hasPrefix:@".retired-"] && [[NSUUID alloc] initWithUUIDString:[n substringFromIndex:9]]) {
      [fm removeItemAtPath:entry error:nil];
    } else if (![n hasPrefix:@"."]) {
      if (!absent([entry stringByAppendingPathComponent:@".install.plist"])) {
        @autoreleasepool { processClaim(entry, blocked); }
      } else if (realDirectory([entry stringByAppendingPathComponent:@"input"])) {
        [ready addObject:entry];
      } else {
        rmdir(entry.fileSystemRepresentation);
      }
    }
  }
  for (NSString* entry in ready) {
    @autoreleasepool { processClaim(entry, blocked); }
  }
  NSArray* names = [[fm contentsOfDirectoryAtPath:kInbox error:nil] sortedArrayUsingSelector:@selector(compare:)];
  for (NSString* n in names) {
    if ([n hasPrefix:@"."] || [n hasSuffix:@".part"]) continue;
    @autoreleasepool {
      NSString* drop = [kInbox stringByAppendingPathComponent:n];
      NSString* entry = [kTransactions stringByAppendingPathComponent:n];
      if (!absent([drop stringByAppendingPathComponent:@".previous"])) continue;
      if (claimInstall(drop, entry)) processClaim(entry, blocked);
    }
  }
  registerJBApps();
  for (NSString* n in asked) unlink([kInbox stringByAppendingPathComponent:n].fileSystemRepresentation);
}

// Only fixed actions and Settings pages are accepted.
static void runAction(char command) {
  if (command == 'D') { checkNetwork(); return; }
  if (command == 'C' || command == 'N') {
    // SpringBoard presents these in the current interface orientation, without touching the app.
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      dlopen("/System/Library/PrivateFrameworks/AccessibilityUtilities.framework/AccessibilityUtilities", RTLD_LAZY);
    });
    Class cls = NSClassFromString(@"AXSpringBoardServer");
    IDroidAXServer *server = [cls respondsToSelector:@selector(server)] ? [cls server] : nil;
    BOOL ok = command == 'C'
        ? ([server respondsToSelector:@selector(showControlCenter:)] && [server showControlCenter:YES])
        : ([server respondsToSelector:@selector(showNotificationCenter:)] && [server showNotificationCenter:YES]);
    if (!ok) alert(@"Guest quick actions", @"SpringBoard could not open the requested center.");
    return;
  }
  if (command=='E') {
    void *ax=dlopen("/usr/lib/libAccessibility.dylib",RTLD_LAZY);
    void (*enable)(Boolean)=ax?dlsym(ax,"_AXSAssistiveTouchSetEnabled"):NULL;
    if (enable) {
      CFStringRef domain=CFSTR("com.apple.Accessibility"), user=CFSTR("mobile");
      for (NSString *key in @[@"AssistiveTouchEnabled", @"AssistiveTouchUIEnabled"])
        CFPreferencesSetValue((__bridge CFStringRef)key,kCFBooleanTrue,domain,user,kCFPreferencesAnyHost);
      CFPreferencesSynchronize(domain,user,kCFPreferencesAnyHost);
      enable(true);
      void (*enableUI)(Boolean)=dlsym(ax,"_AXSAssistiveTouchSetUIEnabled");
      if(enableUI) enableUI(true);
      CFStringRef *changed=(CFStringRef*)dlsym(ax,"kAXSAssistiveTouchEnabledNotification");
      if(changed && *changed) CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),*changed,NULL,NULL,true);
      return;
    }
    command='A';
  }
  NSString *page = command=='W' ? @"WIFI" : command=='L' ? @"Privacy&path=LOCATION" : command=='A' ? @"ACCESSIBILITY&path=TOUCH_REACHABILITY_TITLE/AIR_TOUCH_TITLE" : nil;
  if (!page) return;
  NSURL *url = [NSURL URLWithString:[@"prefs:root=" stringByAppendingString:page]];
  LSApplicationWorkspace *ws=[NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  BOOL ok=[ws respondsToSelector:@selector(openSensitiveURL:withOptions:)] && [ws openSensitiveURL:url withOptions:@{}];
  if(!ok) {
    void *framework=dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices",RTLD_LAZY);
    Boolean (*openSettingsURL)(CFURLRef,Boolean)=framework?dlsym(framework,"SBSOpenSensitiveURLAndUnlock"):NULL;
    if(openSettingsURL) {
      openSettingsURL((__bridge CFURLRef)url, false);
    }
  }
}

// Open an app as the Mac's "Open" asks, unlocking iOS first as a phone does for an app opened
// from outside while it is locked (LSApplicationWorkspace's open leaves it behind the Lock
// Screen, where it never comes up): FrontBoard's system service with its unlock option. NO when
// FrontBoardServices is not there to ask; the result goes to sayOpened.
@interface FBSSystemService : NSObject
+ (instancetype)sharedService;
- (void)openApplication:(NSString *)bundleID options:(NSDictionary *)options
             withResult:(void (^)(NSError *))result;
@end

// What became of an open, for the host (docker/web-panel.py): "BUNDLE RESULT" in open-result,
// where RESULT is "ok" or why not.
static void sayOpened(NSString *bid, NSString *result) {
  NSLog(@"open %@: %@", bid, result);
  [[NSString stringWithFormat:@"%@ %@", bid, result]
      writeToFile:@"/private/var/idroid/open-result" atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

// debugged: a new process of the app that is held before its first instruction, for a debugger
// (tools/gdbserve), as Xcode has it: iOS then does not count how long it takes to start.
static BOOL openUnlocking(NSString *bid, BOOL debugged) {
  static void *framework;
  if (!framework)
    framework = dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_LAZY);
  NSString *__unsafe_unretained const *unlock = framework
      ? (NSString *__unsafe_unretained const *)dlsym(framework, "FBSOpenApplicationOptionKeyUnlockDevice") : NULL;
  Class service = NSClassFromString(@"FBSSystemService");
  if (!unlock || !*unlock || ![service respondsToSelector:@selector(sharedService)]) return NO;
  NSMutableDictionary *options = [@{*unlock: @YES} mutableCopy];
  if (debugged) {
    NSString *__unsafe_unretained const *debugging = (NSString *__unsafe_unretained const *)dlsym(framework, "FBSOpenApplicationOptionKeyDebuggingOptions");
    NSString *__unsafe_unretained const *wait = (NSString *__unsafe_unretained const *)dlsym(framework, "FBSDebugOptionKeyWaitForDebugger");
    if (!debugging || !*debugging || !wait || !*wait) return NO;
    options[*debugging] = @{*wait: @YES};
  }
  [[service sharedService] openApplication:bid options:options withResult:^(NSError *error) {
    NSError *why = error.userInfo[NSUnderlyingErrorKey] ?: error;
    sayOpened(bid, error ? [NSString stringWithFormat:@"%@ (%@ %ld)",
        why.localizedFailureReason ?: why.localizedDescription, why.domain, (long)why.code] : @"ok");
  }];
  return YES;
}

// A single reader feeds this parser. Keep partial lines across reads and discard
// the rest of a bad line through its newline, even if its suffix is a valid ID.
// "-location LATITUDE LONGITUDE ACCURACY" (degrees, metres) or "-location off". The position
// stays until the next: locationd hands it to every client that asks, as a fix of now.
static void setLocation(const char *args) {
  static CLSimulationManager *manager;
  if (!manager) manager = [NSClassFromString(@"CLSimulationManager") new];
  if (!manager) {
    NSLog(@"location: no CLSimulationManager");
    return;
  }
  double latitude, longitude, accuracy;
  char end;
  if (!strcmp(args, "off")) {
    [manager stopLocationSimulation];
    [manager clearSimulatedLocations];
    [manager flush];
    NSLog(@"location: none");
    return;
  }
  if (sscanf(args, "%lf %lf %lf%c", &latitude, &longitude, &accuracy, &end) != 3 ||
      !CLLocationCoordinate2DIsValid(CLLocationCoordinate2DMake(latitude, longitude)) ||
      !(accuracy > 0 && accuracy < 100000)) {
    NSLog(@"location: bad position");
    return;
  }
  CLLocation *location = [[CLLocation alloc]
      initWithCoordinate:CLLocationCoordinate2DMake(latitude, longitude) altitude:0
      horizontalAccuracy:accuracy verticalAccuracy:-1 timestamp:NSDate.date];
  [manager stopLocationSimulation];
  [manager clearSimulatedLocations];
  [manager appendSimulatedLocation:location];
  [manager flush];
  [manager startLocationSimulation];
  NSLog(@"location: set (accuracy %.0f m)", accuracy);
}

// libSystem's request to launchd for a shut down or restart (what halt(8) calls).
extern int reboot3(uint64_t howto, ...);
#define RB_HALT 0x08  // <sys/reboot.h> (macOS SDK; not in the iOS SDK): halt, do not reboot

static void pkgRestartSpringBoard(void);

// ---- For agents on the host (the Mac app's device control service) ----

static const char kFrontApp[] = "/private/var/idroid/front-app";

// The bundle identifier of the app in front, as SpringBoard tells it (SpringBoardServices'
// SBSCopyFrontmostApplicationDisplayIdentifier); empty on the Home or Lock Screen.
static NSString *frontApp(void) {
  static CFStringRef (*copyFront)(void);
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *h = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
    if (h) copyFront = dlsym(h, "SBSCopyFrontmostApplicationDisplayIdentifier");
  });
  NSString *front = copyFront ? (__bridge_transfer NSString *)copyFront() : nil;
  return front ?: @"";
}

// "-alive": says in kAlive whether SpringBoard answers, for the host to tell a SpringBoard that
// came up from one that hangs while starting (a tweak's constructor that never returns). It is
// asked for its own process id; one that hangs does not answer, so the question runs on a
// thread of its own and the file appears only with an answer.
static const char kAlive[] = "/private/var/idroid/springboard-alive";

static void springBoardAliveForHost(void) {
  unlink(kAlive);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    void *h = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
    int (*pidFor)(CFStringRef, pid_t *) = h ? dlsym(h, "SBSProcessIDForDisplayIdentifier") : NULL;
    pid_t pid = 0;
    BOOL up = pidFor && pidFor(CFSTR("com.apple.springboard"), &pid) && pid > 0;
    [[NSString stringWithFormat:@"%d", up ? pid : 0] writeToFile:@(kAlive) atomically:YES encoding:NSUTF8StringEncoding error:nil];
  });
}

// "-front": says in kFrontApp which app is in front, for the host to tell an agent where it is.
// SpringBoard answers it, so it is asked on a thread of its own, as "-alive" is: a SpringBoard
// that hangs would otherwise hold the reader of the host's commands, and with it every later
// command ("-run", "-respring") that could find out why or recover. One question at a time; a
// "-front" while one waits gets that one's answer, when there is one.
static void frontAppForHost(void) {
  static atomic_bool asking;
  if (atomic_exchange(&asking, true)) return;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    [frontApp() writeToFile:@(kFrontApp) atomically:YES encoding:NSUTF8StringEncoding error:nil];
    atomic_store(&asking, false);
  });
}

@class UIImage;
@interface UIPasteboard : NSObject
+ (instancetype)generalPasteboard;
@property (nonatomic, copy) NSString *string;
@property (nonatomic, readonly) NSInteger changeCount;
@property (nonatomic, readonly) UIImage *image;
- (void)setData:(NSData *)data forPasteboardType:(NSString *)type;
@end

// Pasteboard.framework's connection to the pasteboard's daemon (pasted). iOS asks the user
// before an app pastes what another program copied, unless the paste came from a touch it can
// vouch for; a program with the "proxy-paste-authorization" entitlement may say beforehand that
// one process may paste one state of a pasteboard, as the system's own keyboards do.
@interface IDroidPBServerConnection : NSObject
+ (instancetype)defaultConnection;
@end

// Lets the app in front paste what is on the general pasteboard now (its change count): the
// text an agent on the host types is meant for that app. Returns what came of it.
static NSString *allowFrontAppToPaste(NSInteger changeCount) {
  static int (*pidFor)(CFStringRef, pid_t *);
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *h = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
    if (h) pidFor = dlsym(h, "SBSProcessIDForDisplayIdentifier");
  });
  NSString *front = frontApp();
  if (!front.length) front = @"com.apple.springboard";
  pid_t pid = 0;
  if (!pidFor || !pidFor((__bridge CFStringRef)front, &pid) || pid <= 0) return @"no process in front";
  mach_port_t task = MACH_PORT_NULL;
  audit_token_t token;
  mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
  kern_return_t kr = task_name_for_pid(mach_task_self(), pid, &task);
  if (kr == KERN_SUCCESS) {
    kr = task_info(task, TASK_AUDIT_TOKEN, (task_info_t)&token, &count);
    mach_port_deallocate(mach_task_self(), task);
  }
  if (kr != KERN_SUCCESS) return [NSString stringWithFormat:@"no token of %@ (%d)", front, kr];
  Class cls = NSClassFromString(@"PBServerConnection");
  SEL sel = NSSelectorFromString(@"preauthorizePasteForAuditToken:pasteboardName:changeCount:completionBlock:");
  id connection = [cls respondsToSelector:@selector(defaultConnection)] ? [cls defaultConnection] : nil;
  if (![connection respondsToSelector:sel]) return @"no way to allow it";
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  __block void *problem = NULL;
  ((void (*)(id, SEL, audit_token_t, NSString *, long long, void (^)(void *)))objc_msgSend)(
      connection, sel, token, @"com.apple.UIKit.pboard.general", (long long)changeCount, ^(void *error) {
        problem = error;
        dispatch_semaphore_signal(done);
      });
  if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0) return @"no answer";
  return problem ? @"refused" : @"ok";
}

static NSString *const kPasteText = @"/private/var/idroid/paste-text";
static NSString *const kPasteImage = @"/private/var/idroid/paste-image";
static NSString *const kPasteResult = @"/private/var/idroid/paste-result";

// "-paste": puts the text the host left in kPasteText on the general pasteboard (the host then
// presses Command-V on the device's keyboard: an agent's text that the keyboard's keys cannot
// type, or what the Mac's user copied there), and says in kPasteResult whether it is there.
// "-paste-image": the same for the PNG picture the host left in kPasteImage. The host's file
// is removed at once.
static void pasteNow(BOOL image, NSData *png, NSString *text);

// What reads and writes the pasteboard for the host, one at a time, in the order asked.
static dispatch_queue_t pasteQueue(void) {
  static dispatch_queue_t queue;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    queue = dispatch_queue_create("dev.idroid.installd.paste", DISPATCH_QUEUE_SERIAL);
    dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", RTLD_LAZY);
  });
  return queue;
}

// The pasteboard's change count after the host's own last paste (on pasteQueue).
static NSInteger gHostChange = -1;

static void pasteFromHost(BOOL image) {
  NSString *file = image ? kPasteImage : kPasteText;
  NSData *png = image ? [NSData dataWithContentsOfFile:file] : nil;
  NSString *text = image ? nil : [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil];
  unlink(file.fileSystemRepresentation);
  // The rest asks SpringBoard which app is in front (allowFrontAppToPaste), so it runs on a queue
  // of its own, as "-run" does: a SpringBoard that hangs would otherwise hold the reader of the
  // host's commands.
  dispatch_async(pasteQueue(), ^{ @autoreleasepool { pasteNow(image, png, text); } });
}

static void pasteNow(BOOL image, NSData *png, NSString *text) {
  NSString *result = image ? @"no picture" : @"no text";
  if (image ? png.length > 0 : text.length > 0) {
    @try {
      UIPasteboard *board = [NSClassFromString(@"UIPasteboard") generalPasteboard];
      if (!board) result = @"no pasteboard";
      else {
        // Whether it took is told by the count of changes: reading the text back would have
        // iOS ask the user whether this daemon may paste.
        NSInteger before = board.changeCount;
        if (image) [board setData:png forPasteboardType:@"public.png"];
        else board.string = text;
        if (board.changeCount == before) result = @"not kept";
        else {
          gHostChange = board.changeCount;
          // (When this fails the text is still there: iOS then asks before the app pastes.)
          NSString *allowed = allowFrontAppToPaste(board.changeCount);
          result = [allowed isEqualToString:@"ok"] ? @"ok" : [@"ok, to be asked: " stringByAppendingString:allowed];
        }
      }
    } @catch (NSException *e) {
      result = [@"exception " stringByAppendingString:e.name];
    }
  }
  NSLog(@"paste for the host: %@", result);
  [result writeToFile:kPasteResult atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

// "-photo TOKEN": adds the pictures and videos the host left in photos/TOKEN to Photos, and says in
// photos/TOKEN.result "ok", or why not. Photos' own classes, looked up as they are used: not every
// system has them.
static NSString *const kPhotos = @"/private/var/idroid/photos";

@protocol IDroidPhotoLibrary <NSObject>
+ (id)sharedPhotoLibrary;
- (BOOL)performChangesAndWait:(dispatch_block_t)change error:(NSError **)error;
@end
@protocol IDroidPhotoCreation <NSObject>
+ (id)creationRequestForAsset;
- (void)addResourceWithType:(NSInteger)type fileURL:(NSURL *)url options:(id)options;
@end

static NSString *addPhotos(NSString *folder) {
  dlopen("/System/Library/Frameworks/Photos.framework/Photos", RTLD_LAZY);
  Class library = NSClassFromString(@"PHPhotoLibrary"), creation = NSClassFromString(@"PHAssetCreationRequest");
  if (!library || !creation) return @"this system has no Photos";
  NSArray *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:folder error:nil];
  if (!names.count) return @"no picture";
  for (NSString *name in names) {
    NSURL *url = [NSURL fileURLWithPath:[folder stringByAppendingPathComponent:name]];
    const BOOL movie = [@[ @"mov", @"mp4", @"m4v" ] containsObject:name.pathExtension.lowercaseString];
    NSError *error = nil;
    @try {
      if (![(id<IDroidPhotoLibrary>)[library sharedPhotoLibrary] performChangesAndWait:^{
            // (PHAssetResourceTypePhoto 1, PHAssetResourceTypeVideo 2)
            [(id<IDroidPhotoCreation>)[creation creationRequestForAsset] addResourceWithType:movie ? 2 : 1 fileURL:url options:nil];
          } error:&error])
        return [NSString stringWithFormat:@"Photos did not take it: %@", error.localizedDescription ?: @"no reason given"];
    } @catch (NSException *e) {
      return [@"exception " stringByAppendingString:e.reason ?: e.name];
    }
  }
  return @"ok";
}

static void addPhotosForHost(NSString *token) {
  static dispatch_queue_t queue;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ queue = dispatch_queue_create("dev.idroid.installd.photo", DISPATCH_QUEUE_SERIAL); });
  if (!token.length || [token containsString:@"/"] || [token hasPrefix:@"."]) return;
  dispatch_async(queue, ^{ @autoreleasepool {
    NSString *folder = [kPhotos stringByAppendingPathComponent:token];
    NSString *result = addPhotos(folder);
    NSLog(@"photo for the host: %@", result);
    [result writeToFile:[folder stringByAppendingString:@".result"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
  } });
}

// "-copied N": what was copied in iOS, for the Mac's pasteboard. kCopied then holds a JSON
// object: "count", the pasteboard's change count, and where that is not N (what the host saw
// last; none given: only the count is wanted) and the host did not put it there itself, "text", or
// "image" (a PNG in base64). The host removes the file.
static NSString *const kCopied = @"/private/var/idroid/copied";
static const NSUInteger kCopiedTextLimit = 1 << 20, kCopiedImageLimit = 16 << 20;

static NSDictionary *copiedSince(NSInteger since, BOOL wanted) {
  UIPasteboard *board = [NSClassFromString(@"UIPasteboard") generalPasteboard];
  if (!board) return @{};
  NSInteger count = board.changeCount;
  NSMutableDictionary *answer = [@{@"count": @(count)} mutableCopy];
  if (!wanted || count == since || count == gHostChange) return answer;
  // (com.apple.Pasteboard.paste-unchecked, in entitlements.plist: iOS does not ask about this.)
  NSString *text = board.string;
  if (text.length) {
    if ([text lengthOfBytesUsingEncoding:NSUTF8StringEncoding] <= kCopiedTextLimit) answer[@"text"] = text;
    else answer[@"problem"] = @"the text is too long";
    return answer;
  }
  UIImage *image = board.image;
  NSData *(*pngOf)(UIImage *) = dlsym(RTLD_DEFAULT, "UIImagePNGRepresentation");
  NSData *png = image && pngOf ? pngOf(image) : nil;
  if (png.length > kCopiedImageLimit) answer[@"problem"] = @"the picture is too large";
  else if (png.length) answer[@"image"] = [png base64EncodedStringWithOptions:0];
  return answer;
}

static void copiedForHost(const char *since) {
  BOOL wanted = *since != 0;
  NSInteger seen = wanted ? strtol(since, NULL, 10) : 0;
  dispatch_async(pasteQueue(), ^{ @autoreleasepool {
    NSDictionary *answer;
    @try { answer = copiedSince(seen, wanted); }
    @catch (NSException *e) { answer = @{@"problem": e.name}; }
    NSData *json = [NSJSONSerialization dataWithJSONObject:answer options:0 error:nil];
    NSString *part = [kCopied stringByAppendingString:@".part"];
    unlink(part.fileSystemRepresentation);
    int fd = open(part.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return;
    NSFileHandle *file = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
    if ([file writeData:json error:nil]) rename(part.fileSystemRepresentation, kCopied.fileSystemRepresentation);
  }});
}

// "-run": the host (the web panel, for `carryseed exec` and `carryseed tweak`) left a command
// in kRunRequest, a JSON object: "argv" (the program by its full path, and its arguments),
// "user" ("root", the default, or "mobile"), "timeout" (seconds, 60 by default, 1800 at
// most), "cwd". It is run with its output, both streams, in kRunOutput, and kRunResult then
// says "exit N", "signal N", "timeout", or "error WHY". One at a time.
// The request counts only as a file that root owns and no one else can write: the host
// writes it from outside iOS, and a program inside iOS that writes "-run" to the command
// pipe has no such file to offer.
static NSString *const kRunRequest = @"/private/var/idroid/run-request";
static NSString *const kRunOutput = @"/private/var/idroid/run-output";
static NSString *const kRunResult = @"/private/var/idroid/run-result";

static NSString *runCommand(NSDictionary *request) {
  NSArray *args = request[@"argv"];
  if (![args isKindOfClass:NSArray.class] || !args.count || args.count > 255) return @"error no argv";
  char *argv[257];
  int argc = 0;
  for (id a in args) {
    if (![a isKindOfClass:NSString.class]) return @"error argv is not text";
    argv[argc++] = (char *)[a UTF8String];
  }
  argv[argc] = NULL;
  if (argv[0][0] != '/') return @"error the program needs its full path";
  BOOL mobile = [request[@"user"] isEqual:@"mobile"];
  NSNumber *limit = request[@"timeout"];
  double timeout = [limit isKindOfClass:NSNumber.class] ? MIN(MAX(limit.doubleValue, 1), 1800) : 60;
  NSString *cwd = [request[@"cwd"] isKindOfClass:NSString.class] ? request[@"cwd"] : (mobile ? @"/var/mobile" : @"/");
  int out = open(kRunOutput.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (out < 0) return [NSString stringWithFormat:@"error output: %s", strerror(errno)];
  char *envp[] = {
      (char *)packagesPath(),
      (char *)(mobile ? "HOME=/var/mobile" : "HOME=/var/root"),
      (char *)(mobile ? "USER=mobile" : "USER=root"),
      (char *)(mobile ? "LOGNAME=mobile" : "LOGNAME=root"),
      (char *)(jbRoothide ? "TMPDIR=/tmp" : "TMPDIR=/var/tmp"),
      (char *)"TERM=dumb",
      NULL,
  };
  // fork, not posix_spawn: the child changes its user before the program starts. Only
  // async-signal-safe calls follow in the child.
  const char *dir = cwd.fileSystemRepresentation;
  pid_t child = fork();
  if (child < 0) {
    int e = errno;
    close(out);
    return [NSString stringWithFormat:@"error fork: %s", strerror(e)];
  }
  if (child == 0) {
    setpgid(0, 0);
    int null = open("/dev/null", O_RDONLY);
    if (null >= 0) dup2(null, 0);
    dup2(out, 1);
    dup2(out, 2);
    if (chdir(dir) != 0) chdir("/");
    if (mobile && (setgid(501) != 0 || setuid(501) != 0)) _exit(126);
    execve(argv[0], argv, envp);
    const char *why = strerror(errno);
    write(2, argv[0], strlen(argv[0]));
    write(2, ": ", 2);
    write(2, why, strlen(why));
    write(2, "\n", 1);
    _exit(127);
  }
  close(out);
  int status = 0;
  CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + timeout;
  for (;;) {
    pid_t r = waitpid(child, &status, WNOHANG);
    if (r == child) break;
    if (r < 0 && errno != EINTR) return [NSString stringWithFormat:@"error wait: %s", strerror(errno)];
    if (CFAbsoluteTimeGetCurrent() > deadline) {
      kill(-child, SIGKILL);
      kill(child, SIGKILL);
      while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
      return @"timeout";
    }
    usleep(20000);
  }
  if (WIFSIGNALED(status)) return [NSString stringWithFormat:@"signal %d", WTERMSIG(status)];
  return [NSString stringWithFormat:@"exit %d", WEXITSTATUS(status)];
}

static void runForHost(void) {
  const char *file = kRunRequest.fileSystemRepresentation;
  struct stat st;
  NSDictionary *request = nil;
  if (lstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 077)) {
    NSData *data = [NSData dataWithContentsOfFile:kRunRequest];
    id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    if ([parsed isKindOfClass:NSDictionary.class]) request = parsed;
  }
  unlink(file);
  if (!request) {
    [@"error no request" writeToFile:kRunResult atomically:YES encoding:NSUTF8StringEncoding error:nil];
    return;
  }
  static dispatch_queue_t queue;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ queue = dispatch_queue_create("dev.idroid.installd.run", DISPATCH_QUEUE_SERIAL); });
  dispatch_async(queue, ^{
    NSString *result = runCommand(request);
    NSLog(@"run for the host: %@: %@", [request[@"argv"] firstObject], result);
    [result writeToFile:kRunResult atomically:YES encoding:NSUTF8StringEncoding error:nil];
  });
}

// "-kill BUNDLE": ends the processes of one app (it and its extensions), for the host to
// start it again with a tweak installed since. kKillResult says how many, or why none.
static NSString *const kKillResult = @"/private/var/idroid/kill-result";

static void killAppForHost(NSString *ident) {
  NSString *result = @"not installed";
  LSApplicationProxy *proxy = [NSClassFromString(@"LSApplicationProxy") applicationProxyForIdentifier:ident];
  NSString *dir = proxy.bundleURL.path.stringByResolvingSymlinksInPath;
  if (dir.length) {
    NSString *prefix = [dir stringByAppendingString:@"/"];
    static pid_t pids[8192];
    int n = proc_listallpids(pids, sizeof pids), ended = 0;
    for (int i = 0; i < n && i < (int)(sizeof pids / sizeof pids[0]); ++i) {
      char path[PATH_MAX];
      if (pids[i] <= 1 || proc_pidpath(pids[i], path, sizeof path) <= 0) continue;
      NSString *p = @(path);
      if (([p hasPrefix:prefix] || [[@"/private" stringByAppendingString:p] hasPrefix:prefix]) && kill(pids[i], SIGKILL) == 0)
        ended++;
    }
    result = [NSString stringWithFormat:@"ended %d", ended];
  }
  NSLog(@"kill %@ for the host: %@", ident, result);
  [result writeToFile:kKillResult atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

static void openAppByte(char c) {
  static char line[256];
  static size_t len;
  if (c != '\n') {
    if (len < 255 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ' '))
      line[len++] = c;
    else
      len = sizeof line;
    return;
  }
  size_t n = len;
  len = 0;
  if (!n || n == sizeof line) return;
  line[n] = 0;
  // "-timezone" (no bundle ID starts with '-'): the host has pointed the zone links at
  // another zone. Post what Settings posts when it sets the time zone, so that libc and
  // CFTimeZone read the zone again and the status bar's clock follows.
  if (!strcmp(line, "-timezone")) {
    notify_post("com.apple.system.timezone");
    notify_post("SignificantTimeChangeNotification");
    NSLog(@"time zone changed by the host");
    return;
  }
  if (!strncmp(line, "-location ", 10)) {
    setLocation(line + 10);
    return;
  }
  // "-shutdown": the Mac is quitting. Shut iOS down the way its Power Off does: launchd stops
  // its jobs and calls reboot(RB_HALT), which ends the system (ikernel), and then the VM.
  if (!strcmp(line, "-shutdown")) {
    NSLog(@"shutting down for the host");
    if (reboot3(RB_HALT) != 0) NSLog(@"reboot3: %s", strerror(errno));
    return;
  }
  // "-respring": Device > Restart SpringBoard on the Mac. What Sileo's sbreload does, so that
  // SpringBoard starts again with the tweaks installed since.
  if (!strcmp(line, "-front")) {
    frontAppForHost();
    return;
  }
  if (!strcmp(line, "-alive")) {
    springBoardAliveForHost();
    return;
  }
  if (!strcmp(line, "-paste") || !strcmp(line, "-paste-image")) {
    pasteFromHost(line[6] != 0);
    return;
  }
  if (!strncmp(line, "-copied", 7) && (line[7] == 0 || line[7] == ' ')) {
    copiedForHost(line[7] ? line + 8 : "");
    return;
  }
  if (!strncmp(line, "-photo ", 7)) {
    addPhotosForHost([NSString stringWithUTF8String:line + 7]);
    return;
  }
  if (!strcmp(line, "-run")) {
    runForHost();
    return;
  }
  if (!strncmp(line, "-kill ", 6)) {
    killAppForHost([NSString stringWithUTF8String:line + 6]);
    return;
  }
  if (!strcmp(line, "-respring")) {
    NSLog(@"restarting SpringBoard for the host");
    pkgRestartSpringBoard();
    return;
  }
  if (!strncmp(line, "-uninstall ", 11)) {
    NSString* ident = [NSString stringWithUTF8String:line + 11];
    NSString* why;
    @synchronized(installLock()) { why = uninstallApp(ident); }
    NSLog(@"uninstall %@: %@", ident, why ?: @"removed");
    return;
  }
  const bool debugged = !strncmp(line, "-debug ", 7);
  NSString *bid = [NSString stringWithUTF8String:line + (debugged ? 7 : 0)];
  LSApplicationWorkspace *ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
  if (![ws applicationIsInstalled:bid])
    sayOpened(bid, @"not installed");
  else if (debugged) {
    if (!openUnlocking(bid, YES)) sayOpened(bid, @"this system does not hold an app for a debugger");
  } else if (!openUnlocking(bid, NO))
    sayOpened(bid, [ws openApplicationWithBundleID:bid] ? @"ok" : @"iOS did not open it");
}

// The host closes its writer after each action. Keep a reader alive across every
// handover so a second writer can never drop a command into a disappearing pipe.
static void watchControls(const char *path, void (*consume)(char)) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    struct pollfd p = {open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC), POLLIN, 0};
    while (p.fd >= 0) {
      if (poll(&p, 1, -1) < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (p.revents & (POLLERR | POLLNVAL)) break;
      if (p.revents & POLLIN) {
        char commands[64];
        ssize_t n = read(p.fd, commands, sizeof commands);
        if (n < 0 && errno != EINTR && errno != EAGAIN) break;
        for (ssize_t i = 0; i < n; ++i) @autoreleasepool { consume(commands[i]); }
      }
      if (p.revents & POLLHUP) {
        // A fresh Linux FIFO reader waits for the next writer without polling the old HUP.
        // Open it before closing the old one: unread bytes stay in the same kernel pipe.
        int next;
        do { next = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC); } while (next < 0 && errno == EINTR);
        close(p.fd);
        p.fd = next;
      }
    }
    if (p.fd >= 0) close(p.fd);
    NSLog(@"%s reader stopped", path);
  });
}

// ---- Rootless bootstrap one-time preparation (serialized off the critical watchHome path) ----

static void repairDpkgStatusVirtualPackages(void) {
  NSString* statusPath = jbPath(@"Library/dpkg/status");
  NSString* status = [NSString stringWithContentsOfFile:statusPath encoding:NSUTF8StringEncoding error:nil];
  if (!status) return;

  NSArray<NSString*>* lines = [status componentsSeparatedByString:@"\n"];
  NSMutableArray<NSString*>* fixed = [NSMutableArray arrayWithCapacity:lines.count + 32];
  for (NSString* line in lines) {
    if ([line hasPrefix:@"Package: "] && fixed.count > 0 && [fixed.lastObject length] > 0) {
      [fixed addObject:@""];
    }
    [fixed addObject:line];
  }
  NSMutableString* out = [[fixed componentsJoinedByString:@"\n"] mutableCopy];
  // Bootstrap can recreate the dpkg status file after fwprep populated it.
  NSString* version = [NSDictionary dictionaryWithContentsOfFile:@"/System/Library/CoreServices/SystemVersion.plist"][@"ProductVersion"];
  if (!version.length) version = @"27.2.1";
  NSString* const kPkgs[][3] = {
      {@"firmware", version, @"Virtual iOS firmware version package"},
      {@"cy+os.ios", version, @"Virtual iOS operating system package"},
      {@"cy+cpu.arm64", @"0", @"Virtual arm64 CPU architecture package"},
      {@"org.swift.libswift", @"5.0", @"Virtual Swift runtime package"},
      {@"libkrw0-plugin", @"1.0", @"Virtual libkrw plugin placeholder"},
  };
  for (size_t i = 0; i < sizeof(kPkgs) / sizeof(kPkgs[0]); ++i) {
    NSString* needle = [NSString stringWithFormat:@"Package: %@\n", kPkgs[i][0]];
    if (![out hasPrefix:needle] && ![out containsString:[@"\n" stringByAppendingString:needle]]) {
      if (out.length > 0 && ![out hasSuffix:@"\n\n"]) {
        [out appendString:[out hasSuffix:@"\n"] ? @"\n" : @"\n\n"];
      }
      [out appendFormat:@"Package: %@\nStatus: install ok installed\nPriority: required\n"
                         "Section: System\nMaintainer: iDroid\nArchitecture: %@\n"
                         "Version: %@\nDescription: %@\n\n",
                        kPkgs[i][0], jbRoothide ? @"iphoneos-arm64e" : @"iphoneos-arm64", kPkgs[i][1], kPkgs[i][2]];
    }
  }
  if (![out isEqualToString:status]) {
    [out writeToFile:statusPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
  }
}

static void prepBootstrapOnce(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    @autoreleasepool {
      if (!jbRoot) return;

      // Run Procursus's one-time prep_bootstrap.sh without interactive prompts so base package
      // postinst scripts and pwd_mkdb run while keeping the guest root account locked. (roothide's
      // shell sees the jbroot as /.)
      struct stat st;
      if (stat(jbPath(@"prep_bootstrap.sh").fileSystemRepresentation, &st) == 0) {
        NSString* sh = jbPath(@"bin/sh");
        char* argv[] = {(char*)sh.fileSystemRepresentation,
                        (char*)(jbRoothide ? "/prep_bootstrap.sh" : "/var/jb/prep_bootstrap.sh"), NULL};
        char* envp[] = {
            (char*)"NO_PASSWORD_PROMPT=1",
            (char*)packagesPath(),
            NULL,
        };
        pid_t pid = -1;
        int rc = posix_spawn(&pid, argv[0], NULL, NULL, argv, envp);
        if (rc == 0) {
          int status = 0;
          while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
          NSLog(@"prep_bootstrap.sh exited with status %d", status);
        } else {
          NSLog(@"prep_bootstrap.sh spawn failed: %s", strerror(rc));
        }
      }

      repairDpkgStatusVirtualPackages();
      ensureManagedHelpers();
    }
  });
}

// ---- Scoped, peer-authenticated package-management service (/private/var/idroid/pkgd.sock) ----

static const char kPkgSock[] = "/private/var/idroid/pkgd.sock";
static const uint32_t kPkgMagic = 0x4944504Bu;  // "IDPK"
enum { kPkgMaxArgs = 256 };
static const uint32_t kPkgMaxArgLen = 16384u;
static const size_t kPkgMaxTotalBytes = 256u * 1024u;

static BOOL pkgWriteAll(int fd, const void* buf, size_t len) {
  const uint8_t* p = (const uint8_t*)buf;
  while (len > 0) {
    ssize_t n = write(fd, p, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      return NO;
    }
    p += (size_t)n;
    len -= (size_t)n;
  }
  return YES;
}

static BOOL pkgReadAll(int fd, void* buf, size_t len) {
  uint8_t* p = (uint8_t*)buf;
  while (len > 0) {
    ssize_t n = read(fd, p, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      return NO;
    }
    if (n == 0) return NO;
    p += (size_t)n;
    len -= (size_t)n;
  }
  return YES;
}

static void pkgSendFrame(int fd, uint8_t tag, const void* data, uint32_t len) {
  uint8_t hdr[5];
  hdr[0] = tag;
  memcpy(hdr + 1, &len, sizeof len);
  if (!pkgWriteAll(fd, hdr, sizeof hdr)) return;
  if (len > 0) (void)pkgWriteAll(fd, data, len);
}

static void pkgSendExit(int fd, int32_t code) {
  pkgSendFrame(fd, 'X', &code, sizeof code);
}

static void pkgSendError(int fd, const char* msg) {
  pkgSendFrame(fd, 'E', msg, (uint32_t)strlen(msg));
  pkgSendExit(fd, 1);
}

static BOOL pkgVerifySileoBundleDir(NSString* bundleDir) {
  if (!bundleDir) return NO;
  NSDictionary* info = installDictionary([bundleDir stringByAppendingPathComponent:@"Info.plist"]);
  NSString* bid = [info isKindOfClass:NSDictionary.class] ? info[@"CFBundleIdentifier"] : nil;
  return [bid isKindOfClass:NSString.class] && [bid isEqualToString:@"org.coolstar.SileoStore"];
}

static BOOL pkgIsDirectRebootHelperPath(const char* peerReal) {
  if (!jbRoot) return NO;
  for (NSString* rel in @[ @"usr/bin/sbreload", @"usr/bin/ldrestart", @"usr/bin/launchctl", @"sbin/reboot" ])
    if (strcmp(peerReal, jbPath(rel).fileSystemRepresentation) == 0) return YES;
  return NO;
}

static BOOL authenticatePkgPeer(int cfd, BOOL* outRebootOnly) {
  if (outRebootOnly) *outRebootOnly = NO;
  int32_t peerPid = 0;
  socklen_t plen = sizeof peerPid;
  if (getsockopt(cfd, 0 /* SOL_LOCAL */, 2 /* LOCAL_PEERPID */, &peerPid, &plen) != 0 ||
      plen != sizeof peerPid || peerPid <= 1) {
    return NO;
  }

  char peerRaw[4096];
  if (proc_pidpath(peerPid, peerRaw, (uint32_t)sizeof peerRaw) <= 0) return NO;
  char peerReal[PATH_MAX];
  if (!realpath(peerRaw, peerReal)) return NO;

  uint32_t shortInfo[16] = {0};
  if (proc_pidinfo(peerPid, 13, 0, shortInfo, (int)sizeof shortInfo) < 16) return NO;
  int32_t ppid = (int32_t)shortInfo[1];
  if (ppid <= 1) return NO;

  char parentRaw[4096];
  if (proc_pidpath(ppid, parentRaw, (uint32_t)sizeof parentRaw) <= 0) return NO;
  char parentReal[PATH_MAX];
  if (!realpath(parentRaw, parentReal)) return NO;

  const char* kContainerPrefix = "/private/var/containers/Bundle/Application/";
  const char* kJbAppsPrefix = [jbPath(@"Applications") stringByAppendingString:@"/"].fileSystemRepresentation;

  if (pkgIsDirectRebootHelperPath(peerReal)) {
    const char* kSileoSuffix = "/Sileo.app/Sileo";
    size_t plenStr = strlen(parentReal);
    size_t slen = strlen(kSileoSuffix);
    if (plenStr <= slen || strcmp(parentReal + plenStr - slen, kSileoSuffix) != 0) return NO;
    if (strncmp(parentReal, kContainerPrefix, strlen(kContainerPrefix)) != 0 &&
        strncmp(parentReal, kJbAppsPrefix, strlen(kJbAppsPrefix)) != 0) {
      return NO;
    }
    size_t bLen = plenStr - strlen("/Sileo");
    NSString* bundleDir = [[NSString alloc] initWithBytes:parentReal length:bLen encoding:NSUTF8StringEncoding];
    if (!pkgVerifySileoBundleDir(bundleDir)) return NO;
    if (outRebootOnly) *outRebootOnly = YES;
    return YES;
  }

  const char* kHelperSuffix = "/Sileo.app/giveMeRoot";
  size_t len = strlen(peerReal);
  size_t sufLen = strlen(kHelperSuffix);
  if (len <= sufLen || strcmp(peerReal + len - sufLen, kHelperSuffix) != 0) return NO;
  if (strncmp(peerReal, kContainerPrefix, strlen(kContainerPrefix)) != 0 &&
      strncmp(peerReal, kJbAppsPrefix, strlen(kJbAppsPrefix)) != 0) {
    return NO;
  }

  size_t bundleLen = len - strlen("/giveMeRoot");
  NSString* bundleDir = [[NSString alloc] initWithBytes:peerReal length:bundleLen encoding:NSUTF8StringEncoding];
  if (!pkgVerifySileoBundleDir(bundleDir)) return NO;

  NSString* expectedParent = [bundleDir stringByAppendingPathComponent:@"Sileo"];
  return strcmp(parentReal, expectedParent.fileSystemRepresentation) == 0;
}

static BOOL pkgHasDotDot(const char* p) {
  if (!p || p[0] != '/') return YES;
  const char* cur = p;
  while (*cur) {
    while (*cur == '/') ++cur;
    const char* seg = cur;
    while (*cur && *cur != '/') ++cur;
    size_t slen = (size_t)(cur - seg);
    if (slen == 2 && seg[0] == '.' && seg[1] == '.') return YES;
  }
  return NO;
}

static const char* pkgNormalizePath(const char* p) {
  if (strncmp(p, "/private/var/", 13) == 0 || strncmp(p, "/private/tmp/", 13) == 0 ||
      strcmp(p, "/private/tmp") == 0) {
    return p + 8;
  }
  return p;
}

static BOOL pkgMatchesDir(const char* norm, const char* dir) {
  size_t dlen = strlen(dir);
  return strncmp(norm, dir, dlen) == 0 && (norm[dlen] == '/' || norm[dlen] == '\0');
}

// The directories the package managers may write, from the packages' root.
static NSArray<NSString*>* pkgWritableDirs(void) {
  return @[ @"etc/apt", @"var/lib/apt", @"var/cache/apt", @"Library/dpkg", @"Library/LaunchDaemons", @"tmp" ];
}

// roothide: the real path a tool that sees the jbroot as / means by p (a path in the jbroot
// may also be given whole, and /rootfs is iOS's own root). NO when it is too long.
static BOOL pkgRoothidePath(const char* p, char* out, size_t n) {
  const char* root = jbRoot.fileSystemRepresentation;
  const char* bare = root + 8;  // without "/private"
  int w;
  if (strncmp(p, root, strlen(root)) == 0 || strncmp(p, bare, strlen(bare)) == 0)
    w = snprintf(out, n, "%s", p);
  else if (strncmp(p, "/rootfs/", 8) == 0)
    w = snprintf(out, n, "%s", p + 7);
  else
    w = snprintf(out, n, "%s%s", root, p);
  return w > 0 && (size_t)w < n;
}

// realpath of p, or of its nearest existing parent (with the rest of p after it).
static BOOL pkgRealPrefix(const char* p, char* resolved) {
  char probe[PATH_MAX];
  if (snprintf(probe, sizeof probe, "%s", p) >= (int)sizeof probe) return NO;
  while (!realpath(probe, resolved)) {
    char* slash = strrchr(probe, '/');
    if (!slash || slash == probe) return NO;
    *slash = '\0';
  }
  return YES;
}

static BOOL pkgRoothideWritable(const char* p) {
  char mapped[PATH_MAX], resolved[PATH_MAX], dir[PATH_MAX];
  if (!pkgRoothidePath(p, mapped, sizeof mapped) || !pkgRealPrefix(mapped, resolved)) return NO;
  for (NSString* rel in pkgWritableDirs()) {
    // The directory as it is (var is in the jbroot's second directory), or as it would be.
    if (!pkgRealPrefix(jbPath(rel).fileSystemRepresentation, dir)) continue;
    if (pkgMatchesDir(resolved, dir)) return YES;
  }
  return NO;
}

static BOOL pkgIsWritablePath(const char* p) {
  if (pkgHasDotDot(p)) return NO;
  if (jbRoothide) return pkgRoothideWritable(p);
  const char* n = pkgNormalizePath(p);
  if (!(pkgMatchesDir(n, "/var/jb/etc/apt") ||
        pkgMatchesDir(n, "/var/jb/var/lib/apt") ||
        pkgMatchesDir(n, "/var/jb/var/cache/apt") ||
        pkgMatchesDir(n, "/var/jb/Library/dpkg") ||
        pkgMatchesDir(n, "/var/jb/Library/LaunchDaemons") ||
        pkgMatchesDir(n, "/var/jb/tmp"))) {
    return NO;
  }
  char probe[PATH_MAX];
  if (snprintf(probe, sizeof probe, "%s", p) >= (int)sizeof probe) return NO;
  char resolved[PATH_MAX];
  while (!realpath(probe, resolved)) {
    char* slash = strrchr(probe, '/');
    if (!slash || slash == probe) return NO;
    *slash = '\0';
  }
  const char* rn = pkgNormalizePath(resolved);
  return pkgMatchesDir(rn, "/var/jb/etc/apt") ||
         pkgMatchesDir(rn, "/var/jb/var/lib/apt") ||
         pkgMatchesDir(rn, "/var/jb/var/cache/apt") ||
         pkgMatchesDir(rn, "/var/jb/Library/dpkg") ||
         pkgMatchesDir(rn, "/var/jb/Library/LaunchDaemons") ||
         pkgMatchesDir(rn, "/var/jb/tmp");
}

static BOOL pkgIsReadableSourcePath(const char* p) {
  if (pkgIsWritablePath(p)) return YES;
  if (pkgHasDotDot(p)) return NO;
  const char* n = pkgNormalizePath(p);
  if (jbRoothide && strncmp(n, "/rootfs/", 8) == 0) n = pkgNormalizePath(n + 7);
  return pkgMatchesDir(n, "/var/mobile/Containers/Data/Application") ||
         pkgMatchesDir(n, "/tmp");
}

static BOOL pkgIsValidChmodMode(const char* m) {
  if (!m || !m[0]) return NO;
  size_t len = strlen(m);
  if (len >= 3 && len <= 4) {
    BOOL octal = YES;
    for (size_t i = 0; i < len; ++i) {
      if (m[i] < '0' || m[i] > '7') { octal = NO; break; }
    }
    if (octal) return YES;
  }
  const char* p = m;
  while (*p == 'u' || *p == 'g' || *p == 'o' || *p == 'a') ++p;
  if (*p != '+' && *p != '-' && *p != '=') return NO;
  ++p;
  if (!*p) return NO;
  while (*p) {
    if (*p != 'r' && *p != 'w' && *p != 'x' && *p != 'X') return NO;
    ++p;
  }
  return YES;
}

static BOOL pkgIsValidChownSpec(const char* s) {
  if (!s || !s[0]) return NO;
  const char* colon = strchr(s, ':');
  const char* parts[2] = {s, colon ? colon + 1 : NULL};
  size_t lens[2] = {colon ? (size_t)(colon - s) : strlen(s), colon ? strlen(colon + 1) : 0};
  if (lens[0] == 0 && lens[1] == 0) return NO;
  for (int i = 0; i < 2; ++i) {
    if (!parts[i] || lens[i] == 0) continue;
    for (size_t j = 0; j < lens[i]; ++j) {
      char c = parts[i][j];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-')) {
        return NO;
      }
    }
  }
  return YES;
}

static void pkgKillByExactPath(const char* const* targets, size_t nTargets) {
  int bytes = proc_listpids(1 /* PROC_ALL_PIDS */, 0, NULL, 0);
  if (bytes <= 0) return;
  size_t count = (size_t)bytes / sizeof(int32_t) + 32;
  int32_t* pids = (int32_t*)calloc(count, sizeof(int32_t));
  if (!pids) return;
  int got = proc_listpids(1, 0, pids, (int)(count * sizeof(int32_t)));
  size_t n = got > 0 ? (size_t)got / sizeof(int32_t) : 0;
  for (size_t t = 0; t < nTargets; ++t) {
    for (size_t i = 0; i < n; ++i) {
      if (pids[i] <= 1) continue;
      char p[4096];
      if (proc_pidpath(pids[i], p, (uint32_t)sizeof p) > 0) {
        if (strcmp(p, targets[t]) == 0 ||
            (strcmp(targets[t], "Sileo") == 0 && strstr(p, "/Sileo.app/Sileo") != NULL)) {
          kill(pids[i], SIGKILL);
        }
      }
    }
  }
  free(pids);
}

static void pkgRestartSpringBoard(void) {
  static const char* const kTargets[] = {
      "/Applications/Preferences.app/Preferences",
      "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
      "Sileo",
  };
  pkgKillByExactPath(kTargets, 3);
}

static void pkgRestartUserspace(void) {
  pkgRestartSpringBoard();
}

static void closePipePair(int p[2]) {
  if (p[0] >= 0) { close(p[0]); p[0] = -1; }
  if (p[1] >= 0) { close(p[1]); p[1] = -1; }
}

static int pkgRunAllowedBinary(int cfd, const char* binPath, uint32_t argc, char* const* argv) {
  BOOL wantStatusFd5 = NO;
  BOOL wantFinishFd6 = NO;
  for (uint32_t i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "-oAPT::Status-Fd=5") == 0 ||
        strcmp(argv[i], "APT::Status-Fd=5") == 0) {
      wantStatusFd5 = YES;
    } else if (strcmp(argv[i], "-oAPT::Keep-Fds::=6") == 0 ||
               strcmp(argv[i], "APT::Keep-Fds::=6") == 0) {
      wantFinishFd6 = YES;
    }
  }

  int outPipe[2] = {-1, -1};
  int errPipe[2] = {-1, -1};
  int st5Pipe[2] = {-1, -1};
  int fin6Pipe[2] = {-1, -1};
  // Relocate every pipe endpoint above fd 6 so adddup2 onto 1/2/5/6 and subsequent addclose
  // actions can never close or clobber the forwarded child descriptors.
  if (pipe(outPipe) != 0 || pkgRelocatePipeAbove(outPipe, 6) != 0 ||
      pipe(errPipe) != 0 || pkgRelocatePipeAbove(errPipe, 6) != 0 ||
      (wantStatusFd5 && (pipe(st5Pipe) != 0 || pkgRelocatePipeAbove(st5Pipe, 6) != 0)) ||
      (wantFinishFd6 && (pipe(fin6Pipe) != 0 || pkgRelocatePipeAbove(fin6Pipe, 6) != 0))) {
    closePipePair(outPipe);
    closePipePair(errPipe);
    closePipePair(st5Pipe);
    closePipePair(fin6Pipe);
    pkgSendError(cfd, "idroid-pkgd: pipe failed\n");
    return 1;
  }

  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, outPipe[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&fa, errPipe[1], STDERR_FILENO);
  if (wantStatusFd5) posix_spawn_file_actions_adddup2(&fa, st5Pipe[1], 5);
  if (wantFinishFd6) posix_spawn_file_actions_adddup2(&fa, fin6Pipe[1], 6);
  posix_spawn_file_actions_addclose(&fa, outPipe[0]);
  posix_spawn_file_actions_addclose(&fa, outPipe[1]);
  posix_spawn_file_actions_addclose(&fa, errPipe[0]);
  posix_spawn_file_actions_addclose(&fa, errPipe[1]);
  if (wantStatusFd5) {
    posix_spawn_file_actions_addclose(&fa, st5Pipe[0]);
    posix_spawn_file_actions_addclose(&fa, st5Pipe[1]);
  }
  if (wantFinishFd6) {
    posix_spawn_file_actions_addclose(&fa, fin6Pipe[0]);
    posix_spawn_file_actions_addclose(&fa, fin6Pipe[1]);
  }

  char* envp[10];
  int ei = 0;
  envp[ei++] = (char*)packagesPath();
  envp[ei++] = (char*)"HOME=/var/root";
  envp[ei++] = (char*)(jbRoothide ? "TMPDIR=/tmp" : "TMPDIR=/var/jb/tmp");
  envp[ei++] = (char*)"TERM=dumb";
  envp[ei++] = (char*)"DEBIAN_FRONTEND=noninteractive";
  if (wantFinishFd6) {
    envp[ei++] = (char*)"CYDIA=6 1";
    envp[ei++] = (char*)"SILEO=6 1";
  }
  envp[ei] = NULL;

  pid_t child = -1;
  int rc = posix_spawn(&child, binPath, &fa, NULL, argv, envp);
  posix_spawn_file_actions_destroy(&fa);
  close(outPipe[1]);
  close(errPipe[1]);
  if (st5Pipe[1] >= 0) close(st5Pipe[1]);
  if (fin6Pipe[1] >= 0) close(fin6Pipe[1]);
  if (rc != 0) {
    close(outPipe[0]);
    close(errPipe[0]);
    if (st5Pipe[0] >= 0) close(st5Pipe[0]);
    if (fin6Pipe[0] >= 0) close(fin6Pipe[0]);
    char msg[160];
    snprintf(msg, sizeof msg, "idroid-pkgd: spawn %s failed: %s\n", binPath, strerror(rc));
    pkgSendError(cfd, msg);
    return 1;
  }

  struct pollfd pfds[4] = {
      {outPipe[0], POLLIN, 0},
      {errPipe[0], POLLIN, 0},
      {st5Pipe[0], POLLIN, 0},
      {fin6Pipe[0], POLLIN, 0},
  };
  static const uint8_t kTags[4] = {'O', 'E', '5', '6'};
  int openCount = 2 + (st5Pipe[0] >= 0 ? 1 : 0) + (fin6Pipe[0] >= 0 ? 1 : 0);
  uint8_t buf[4096];
  while (openCount > 0) {
    int pr = poll(pfds, 4, -1);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < 4; ++i) {
      if (pfds[i].fd < 0 || !pfds[i].revents) continue;
      if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = read(pfds[i].fd, buf, sizeof buf);
        if (n > 0) {
          pkgSendFrame(cfd, kTags[i], buf, (uint32_t)n);
        } else if (n == 0 || (n < 0 && errno != EINTR)) {
          close(pfds[i].fd);
          pfds[i].fd = -1;
          --openCount;
        }
      }
    }
  }
  for (int i = 0; i < 4; ++i) {
    if (pfds[i].fd >= 0) close(pfds[i].fd);
  }

  int status = 0;
  while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
  int32_t code = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
  pkgSendExit(cfd, code);
  return code;
}

static const char* pkgResolveCommandName(const char* raw) {
  if (!raw || !raw[0]) return NULL;
  if (!strchr(raw, '/')) return raw;
  // roothide's Sileo names its tools by their whole path in the jbroot.
  if (jbRoothide) {
    const char* root = jbRoot.fileSystemRepresentation;
    size_t n = strlen(root);
    if (strncmp(raw, root, n) == 0 && raw[n] == '/') raw += n;
    else if (strncmp(raw, root + 8, n - 8) == 0 && raw[n - 8] == '/') raw += n - 8;
  }
  static const char* const kPrefixes[] = {
      "/var/jb/usr/bin/",
      "/private/var/jb/usr/bin/",
      "/var/jb/bin/",
      "/private/var/jb/bin/",
      "/var/jb/usr/sbin/",
      "/private/var/jb/usr/sbin/",
      "/var/jb/sbin/",
      "/private/var/jb/sbin/",
      "/usr/bin/",
      "/bin/",
      "/usr/sbin/",
      "/sbin/",
  };
  for (size_t i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); ++i) {
    size_t plen = strlen(kPrefixes[i]);
    if (strncmp(raw, kPrefixes[i], plen) == 0 && raw[plen] && !strchr(raw + plen, '/')) {
      return raw + plen;
    }
  }
  return NULL;
}

static void handlePkgClient(int cfd) {
  prepBootstrapOnce();

  BOOL rebootOnly = NO;
  if (!authenticatePkgPeer(cfd, &rebootOnly)) {
    NSLog(@"pkgd: rejected unauthorized peer");
    pkgSendError(cfd, "idroid-pkgd: unauthorized caller\n");
    close(cfd);
    return;
  }

  uint32_t hdr[2] = {0, 0};
  if (!pkgReadAll(cfd, hdr, sizeof hdr) || hdr[0] != kPkgMagic || hdr[1] == 0 || hdr[1] > kPkgMaxArgs) {
    pkgSendError(cfd, "idroid-pkgd: invalid request\n");
    close(cfd);
    return;
  }

  uint32_t argc = hdr[1];
  char** argv = (char**)calloc((size_t)argc + 1, sizeof(char*));
  if (!argv) {
    close(cfd);
    return;
  }

  size_t total = 0;
  BOOL ok = YES;
  for (uint32_t i = 0; i < argc; ++i) {
    uint32_t len = 0;
    if (!pkgReadAll(cfd, &len, sizeof len) || len > kPkgMaxArgLen || total + len > kPkgMaxTotalBytes) {
      ok = NO;
      break;
    }
    argv[i] = (char*)malloc((size_t)len + 1);
    if (!argv[i] || (len > 0 && !pkgReadAll(cfd, argv[i], len))) {
      ok = NO;
      break;
    }
    argv[i][len] = '\0';
    total += len;
  }

  if (!ok) {
    pkgSendError(cfd, "idroid-pkgd: truncated request\n");
    goto done;
  }

  const char* cmd = pkgResolveCommandName(argv[0]);
  if (!cmd) {
    pkgSendError(cfd, "idroid-pkgd: command not permitted\n");
    goto done;
  }

  if (strcmp(cmd, "sbreload") == 0) {
    if (argc != 1) {
      pkgSendError(cfd, "idroid-pkgd: invalid sbreload arguments\n");
    } else {
      pkgRestartSpringBoard();
      pkgSendExit(cfd, 0);
    }
    goto done;
  }

  if (strcmp(cmd, "ldrestart") == 0 || strcmp(cmd, "reboot") == 0 ||
      strcmp(cmd, "userspace_reboot") == 0) {
    BOOL argsOk = (argc == 1) || (argc == 2 && strcmp(cmd, "reboot") == 0 && strcmp(argv[1], "-q") == 0);
    if (!argsOk) {
      pkgSendError(cfd, "idroid-pkgd: invalid reboot arguments\n");
    } else {
      pkgRestartUserspace();
      pkgSendExit(cfd, 0);
    }
    goto done;
  }

  if (strcmp(cmd, "launchctl") == 0) {
    BOOL allowReload = NO;
    BOOL userspace = NO;
    if (argc >= 2 && strcmp(argv[1], "reboot") == 0) {
      allowReload = YES;
      userspace = YES;
    } else if (argc >= 3 && (strcmp(argv[1], "kickstart") == 0 || strcmp(argv[1], "stop") == 0)) {
      for (uint32_t i = 2; i < argc; ++i) {
        if (strcasestr(argv[i], "SpringBoard") != NULL) { allowReload = YES; break; }
      }
    }
    if (!allowReload) {
      pkgSendError(cfd, "idroid-pkgd: launchctl action not permitted\n");
    } else {
      if (userspace) pkgRestartUserspace();
      else pkgRestartSpringBoard();
      pkgSendExit(cfd, 0);
    }
    goto done;
  }

  if (rebootOnly) {
    pkgSendError(cfd, "idroid-pkgd: command not permitted for reboot helper\n");
    goto done;
  }

  if (strcmp(cmd, "sync") == 0) {
    if (argc != 1) {
      pkgSendError(cfd, "idroid-pkgd: invalid sync arguments\n");
    } else {
      sync();
      pkgSendExit(cfd, 0);
    }
    goto done;
  }

  if (strcmp(cmd, "whoami") == 0) {
    if (argc != 1) {
      pkgSendError(cfd, "idroid-pkgd: invalid whoami arguments\n");
    } else {
      pkgSendFrame(cfd, 'O', "root\n", 5);
      pkgSendExit(cfd, 0);
    }
    goto done;
  }

  if (strcmp(cmd, "uicache") == 0) {
    @autoreleasepool { registerJBApps(); }
    pkgSendExit(cfd, 0);
    goto done;
  }

  static const char* const kPkgManagers[] = {
      "apt-get", "apt", "dpkg", "dpkg-deb", "dpkg-query", "dpkg-divert", "dpkg-trigger",
  };
  for (size_t i = 0; i < sizeof(kPkgManagers) / sizeof(kPkgManagers[0]); ++i) {
    if (strcmp(cmd, kPkgManagers[i]) == 0) {
      char binPath[PATH_MAX];
      snprintf(binPath, sizeof binPath, "%s/usr/bin/%s", jbRoot.fileSystemRepresentation, cmd);
      char* orig0 = argv[0];
      argv[0] = binPath;
      pkgRunAllowedBinary(cfd, binPath, argc, argv);
      argv[0] = orig0;
      @autoreleasepool {
        ensureManagedHelpers();
        registerJBApps();
      }
      goto done;
    }
  }

  static const char* const kScopedFileOps[] = {
      "mv", "cp", "rm", "mkdir", "chmod", "chown", "touch", "ln",
  };
  BOOL isFileOp = NO;
  for (size_t i = 0; i < sizeof(kScopedFileOps) / sizeof(kScopedFileOps[0]); ++i) {
    if (strcmp(cmd, kScopedFileOps[i]) == 0) { isFileOp = YES; break; }
  }
  if (isFileOp) {
    uint32_t posIdx[kPkgMaxArgs];
    uint32_t nPos = 0;
    BOOL afterDashDash = NO;
    for (uint32_t i = 1; i < argc; ++i) {
      if (!afterDashDash && strcmp(argv[i], "--") == 0) { afterDashDash = YES; continue; }
      if (!afterDashDash && argv[i][0] == '-' && argv[i][1] != '\0') {
        if (argv[i][1] == '-') {
          pkgSendError(cfd, "idroid-pkgd: flag not permitted\n");
          goto done;
        }
        for (const char* f = argv[i] + 1; *f; ++f) {
          if (*f != 'f' && *f != 'r' && *f != 'R' && *f != 'p' && *f != 'v' &&
              *f != 'n' && *f != 's' && *f != 'i' && *f != 'a') {
            pkgSendError(cfd, "idroid-pkgd: flag not permitted\n");
            goto done;
          }
        }
        continue;
      }
      posIdx[nPos++] = i;
    }

    BOOL allowed = NO;
    if (strcmp(cmd, "mv") == 0 || strcmp(cmd, "cp") == 0) {
      if (nPos >= 2 && pkgIsWritablePath(argv[posIdx[nPos - 1]])) {
        allowed = YES;
        for (uint32_t k = 0; k + 1 < nPos; ++k) {
          if (!pkgIsReadableSourcePath(argv[posIdx[k]])) { allowed = NO; break; }
        }
      }
    } else if (strcmp(cmd, "ln") == 0) {
      if (nPos == 2 && pkgIsWritablePath(argv[posIdx[0]]) && pkgIsWritablePath(argv[posIdx[1]])) {
        allowed = YES;
      }
    } else if (strcmp(cmd, "chmod") == 0) {
      if (nPos >= 2 && pkgIsValidChmodMode(argv[posIdx[0]])) {
        allowed = YES;
        for (uint32_t k = 1; k < nPos; ++k) {
          if (!pkgIsWritablePath(argv[posIdx[k]])) { allowed = NO; break; }
        }
      }
    } else if (strcmp(cmd, "chown") == 0) {
      if (nPos >= 2 && pkgIsValidChownSpec(argv[posIdx[0]])) {
        allowed = YES;
        for (uint32_t k = 1; k < nPos; ++k) {
          if (!pkgIsWritablePath(argv[posIdx[k]])) { allowed = NO; break; }
        }
      }
    } else {  // rm, mkdir, touch
      if (nPos >= 1) {
        allowed = YES;
        for (uint32_t k = 0; k < nPos; ++k) {
          if (!pkgIsWritablePath(argv[posIdx[k]])) { allowed = NO; break; }
        }
      }
    }

    if (!allowed) {
      pkgSendError(cfd, "idroid-pkgd: path outside package-manager directories\n");
      goto done;
    }

    char binPath[PATH_MAX];
    snprintf(binPath, sizeof binPath, "%s/usr/bin/%s", jbRoot.fileSystemRepresentation, cmd);
    char* orig0 = argv[0];
    argv[0] = binPath;
    pkgRunAllowedBinary(cfd, binPath, argc, argv);
    argv[0] = orig0;
    goto done;
  }

  pkgSendError(cfd, "idroid-pkgd: command not permitted\n");

done:
  for (uint32_t i = 0; i < argc; ++i) free(argv[i]);
  free(argv);
  close(cfd);
}

static void watchPkgService(void) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    prepBootstrapOnce();
    if (!jbRoot) return;
    mkdir("/private/var/idroid", 0755);
    unlink(kPkgSock);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
      NSLog(@"pkgd: socket failed: %s", strerror(errno));
      return;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", kPkgSock);
    if (bind(sfd, (struct sockaddr*)&addr, sizeof addr) != 0) {
      NSLog(@"pkgd: bind %s failed: %s", kPkgSock, strerror(errno));
      close(sfd);
      return;
    }
    chmod(kPkgSock, 0666);
    if (listen(sfd, 16) != 0) {
      NSLog(@"pkgd: listen failed: %s", strerror(errno));
      close(sfd);
      return;
    }
    for (;;) {
      int cfd = accept(sfd, NULL, NULL);
      if (cfd < 0) {
        if (errno == EINTR) continue;
        break;
      }
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool { handlePkgClient(cfd); }
      });
    }
    close(sfd);
  });
}

int main(void) {
  @autoreleasepool {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
    int enabled = 0;
    size_t size = sizeof enabled;
    packagesEnabled = sysctlbyname("kern.idroid.packages", &enabled, &size, NULL, 0) == 0 &&
                      size == sizeof enabled && enabled == 1;
    findPackagesRoot();
    watchControls("/dev/idroid-quick-actions", runAction);
    watchControls("/dev/idroid-open-app", openAppByte);
    watchHome();  // first: SpringBoard may finish while the inbox is scanned
    if (packagesEnabled) {
      watchPkgService();
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ loadJBDaemons(); });
    } else {
      unlink(kPkgSock);  // a socket left by an earlier boot
    }
    dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
    [NSFileManager.defaultManager createDirectoryAtPath:kInbox withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* wake = [kInbox stringByAppendingPathComponent:@".wake"];
    struct stat st;
    if (lstat(wake.fileSystemRepresentation, &st) != 0 || !S_ISFIFO(st.st_mode)) {
      unlink(wake.fileSystemRepresentation);
      mkfifo(wake.fileSystemRepresentation, 0666);
    }
    int fd = open(wake.fileSystemRepresentation, O_RDWR | O_CLOEXEC);
    if (fd < 0) NSLog(@"%@: %s; looking every 10 s", wake, strerror(errno));
    // The inbox has a queue of its own: iOS tells the main one that the pasteboard changed, and
    // UIPasteboard goes on answering with what it knew until that is heard.
    dispatch_async(dispatch_queue_create("dev.idroid.installd.inbox", DISPATCH_QUEUE_SERIAL), ^{
      while (true) {
        @synchronized(installLock()) { @autoreleasepool { scan(); } }
        char buf[64];
        if (fd < 0) sleep(10);
        else {
          ssize_t n = read(fd, buf, sizeof buf);
          if (n < 0 && errno != EINTR) exit(1);  // launchd starts it again
          // Guest apps can write the IPA inbox, so it can only open our own app and never carries text.
          // Only the host can write open-app.fifo, and ikernel gives its read end only to this daemon.
          if (n > 0 && memchr(buf, 'C', n)) @autoreleasepool {
            LSApplicationWorkspace *ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
            if ([ws respondsToSelector:@selector(openApplicationWithBundleID:)])
              [ws openApplicationWithBundleID:@"dev.idroid.clip"];
          }
        }
      }
    });
  }
  dispatch_main();
}
