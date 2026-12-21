#import <Foundation/Foundation.h>
#if !__has_feature(objc_arc)
#error "module arcm's -fobjc-arc did not reach its own @source"
#endif
int arc_val(void) {
    @autoreleasepool {
        NSObject* o = [[NSObject alloc] init];
        __weak NSObject* w = o;
        return w ? 3 : 0;
    }
}
