// SPDX-License-Identifier: GPL-3.0-or-later
// An ordinary application's dynamically registered Foundation function must be
// usable. Platform identity affects this API, so this runs from the Data
// volume.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

static id echoValue(id self, SEL selector, id value) { return value; }

int main(void) {
  @autoreleasepool {
    NSExpression *sum = [NSExpression expressionWithFormat:@"sum({})"];
    Class target = object_getClass(sum.operand.constantValue);
    if (!class_addMethod(target, sel_registerName("carryseed_echo:"),
                         (IMP)echoValue, "@@:@"))
      return 1;
    @try {
      NSExpression *expression = [NSExpression
          expressionForFunction:@"carryseed_echo:"
                      arguments:@[ [NSExpression
                                    expressionForConstantValue:@7] ]];
      if (![[expression expressionValueWithObject:nil context:nil] isEqual:@7])
        return 1;
    } @catch (NSException *error) {
      puts("FAIL registered expression");
      return 1;
    } @try {
      [NSExpression expressionForFunction:@"carryseed_missing:" arguments:@[]];
      puts("FAIL missing function accepted");
      return 1;
    } @catch (NSException *error) {
      if (![error.name isEqual:NSInternalInconsistencyException])
        return 1;
    }
    puts("PASS expressionextension");
    return 0;
  }
}
