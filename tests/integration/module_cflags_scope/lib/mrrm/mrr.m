#import <Foundation/Foundation.h>
int mrr_val(void) {
    @autoreleasepool {
        NSString* s = [[[NSString alloc] initWithUTF8String:"four"] autorelease];
        return (int)[s length];
    }
}
