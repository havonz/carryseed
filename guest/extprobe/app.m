// SPDX-License-Identifier: GPL-3.0-or-later
// The app half of extprobe (README.md): writes into the App Group container and the shared
// keychain group, and shows what worked. Results also go to Documents/probe.txt.
#import <Security/Security.h>
#import <UIKit/UIKit.h>
#include "shared.h"

static NSString *probe(void) {
  NSMutableArray<NSString *> *lines = [NSMutableArray array];
  NSURL *group = [NSFileManager.defaultManager
      containerURLForSecurityApplicationGroupIdentifier:@PROBE_GROUP];
  if (!group) {
    [lines addObject:@"group: no container"];
  } else {
    NSURL *marker = [group URLByAppendingPathComponent:@"app.txt"];
    NSString *previous = [NSString stringWithContentsOfURL:marker encoding:NSUTF8StringEncoding error:NULL];
    [lines addObject:[previous hasPrefix:@"from the app at "] ? @"prior write: found" : @"prior write: absent"];
    NSError *err;
    BOOL ok = [[NSString stringWithFormat:@"from the app at %@\n", NSDate.date]
        writeToURL:marker atomically:YES
          encoding:NSUTF8StringEncoding error:&err];
    [lines addObject:ok ? @"group: written" : [NSString stringWithFormat:@"group: %@", err.localizedDescription]];
    NSString *w = [NSString stringWithContentsOfURL:[group URLByAppendingPathComponent:@"widget.txt"]
                                           encoding:NSUTF8StringEncoding error:nil];
    [lines addObject:w ? [@"widget said: " stringByAppendingString:w] : @"widget: not yet"];
  }
  NSDictionary *query = @{(__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
                          (__bridge id)kSecAttrService : @"extprobe",
                          (__bridge id)kSecAttrAccount : @"shared",
                          (__bridge id)kSecAttrAccessGroup : @PROBE_KEYCHAIN_GROUP};
  SecItemDelete((__bridge CFDictionaryRef)query);
  NSMutableDictionary *add = [query mutableCopy];
  add[(__bridge id)kSecValueData] = [@"from the app" dataUsingEncoding:NSUTF8StringEncoding];
  OSStatus st = SecItemAdd((__bridge CFDictionaryRef)add, NULL);
  [lines addObject:[NSString stringWithFormat:@"keychain add: %d", (int)st]];
  NSMutableDictionary *get = [query mutableCopy];
  get[(__bridge id)kSecReturnData] = @YES;
  CFTypeRef data = NULL;
  st = SecItemCopyMatching((__bridge CFDictionaryRef)get, &data);
  [lines addObject:[NSString stringWithFormat:@"keychain read: %d", (int)st]];
  if (data) CFRelease(data);
  NSString *text = [lines componentsJoinedByString:@"\n"];
  NSURL *docs = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask][0];
  [text writeToURL:[docs URLByAppendingPathComponent:@"probe.txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
  return text;
}

@interface ProbeDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation ProbeDelegate
@end

@interface ProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation ProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
  if (![scene isKindOfClass:UIWindowScene.class]) return;
  self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
  UIViewController *vc = [UIViewController new];
  vc.view.backgroundColor = UIColor.systemBackgroundColor;
  UILabel *label = [UILabel new];
  label.numberOfLines = 0;
  label.text = probe();
  label.translatesAutoresizingMaskIntoConstraints = NO;
  [vc.view addSubview:label];
  [label.centerXAnchor constraintEqualToAnchor:vc.view.centerXAnchor].active = YES;
  [label.centerYAnchor constraintEqualToAnchor:vc.view.centerYAnchor].active = YES;
  [label.widthAnchor constraintLessThanOrEqualToAnchor:vc.view.widthAnchor constant:-40].active = YES;
  self.window.rootViewController = vc;
  [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
  @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class)); }
}
