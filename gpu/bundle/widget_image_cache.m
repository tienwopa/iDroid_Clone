// SPDX-License-Identifier: GPL-3.0-or-later

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { MaxImages = 12, MaxBytes = 24 * 1024 * 1024, MaxEncodedBytes = 2 * 1024 * 1024 };

// The keyed-archive class and selectors are interface names observed in local
// QuartzCore widget archives. The original proxy still performs secure decoding.
@interface IDroidWidgetImage : NSObject {
@public
    NSData *key;
    CGImageRef image;
    size_t cost;
}
@end

@implementation IDroidWidgetImage
- (void)dealloc {
    [key release];
    CGImageRelease(image);
    [super dealloc];
}
@end

static NSMutableArray<IDroidWidgetImage *> *images;
static size_t bytes;
static char imageKey;
static SEL imageSelector;
static id (*decodeProxy)(id, SEL, NSCoder *);
static id (*getImage)(id, SEL);

// The complete static PNG is the key, including the palette, transparency and
// color profile. Home Screen layers also archive grayscale and indexed images.
static BOOL eligible(NSData *data, CGImageRef image) {
    static const uint8_t prefix[] = {137,80,78,71,13,10,26,10,0,0,0,13,'I','H','D','R'};
    if (data.length < 33 || data.length > MaxEncodedBytes) return NO;
    const uint8_t *p = data.bytes;
    if (memcmp(p, prefix, sizeof prefix) || p[24] != 8) return NO;
    switch (p[25]) {
        case 0: case 2: case 3: case 4: case 6: break; // PNG color types
        default: return NO;
    }
    // An APNG can select different frames from the same input. Its animation
    // control chunk precedes the first IDAT in a conforming image.
    NSUInteger pos = 8;
    while (data.length - pos >= 12) {
        const uint8_t *chunk = p + pos;
        uint32_t size = (uint32_t)chunk[0] << 24 | (uint32_t)chunk[1] << 16 |
                        (uint32_t)chunk[2] << 8 | chunk[3];
        if (size > data.length - pos - 12 || !memcmp(chunk + 4, "acTL", 4)) return NO;
        if (!memcmp(chunk + 4, "IDAT", 4)) break;
        pos += 12 + (NSUInteger)size;
    }
    if (data.length - pos < 12) return NO;
    return CGImageGetBitsPerComponent(image) == 8 && (CGImageIsMask(image) || !CGImageGetDecode(image));
}

static BOOL sameFormat(CGImageRef a, CGImageRef b) {
    if (CGImageIsMask(a) != CGImageIsMask(b)) return NO;
    if (CGImageIsMask(a)) {
        // The archive can interpret one grayscale PNG as either polarity of a
        // stencil. A mask's decode array, when present, contains one pair.
        const CGFloat *left = CGImageGetDecode(a), *right = CGImageGetDecode(b);
        if (left != right && (!left || !right || left[0] != right[0] || left[1] != right[1])) return NO;
    }
    CGColorSpaceRef x = CGImageGetColorSpace(a), y = CGImageGetColorSpace(b);
    return CGImageGetWidth(a) == CGImageGetWidth(b) && CGImageGetHeight(a) == CGImageGetHeight(b) &&
           CGImageGetBitmapInfo(a) == CGImageGetBitmapInfo(b) &&
           CGImageGetBitsPerPixel(a) == CGImageGetBitsPerPixel(b) &&
           CGImageGetBytesPerRow(a) == CGImageGetBytesPerRow(b) &&
           CGImageGetShouldInterpolate(a) == CGImageGetShouldInterpolate(b) &&
           CGImageGetRenderingIntent(a) == CGImageGetRenderingIntent(b) &&
           (x == y || (x && y && CFEqual(x, y)));
}

// An equal image survives eviction for the lifetime of the calling proxy.
static void reuseImage(id proxy, NSData *data, CGImageRef current) {
    size_t row = CGImageGetBytesPerRow(current), height = CGImageGetHeight(current);
    if (!row || !height || row > (MaxBytes - data.length) / height) return;
    size_t cost = data.length + row * height;
    @synchronized (images) {
        NSUInteger n = images.count;
        for (NSUInteger i = n; i > 0; --i) {
            IDroidWidgetImage *entry = [images objectAtIndex:i - 1];
            if (entry->key.length != data.length || ![entry->key isEqualToData:data] ||
                !sameFormat(current, entry->image)) continue;
            objc_setAssociatedObject(proxy, &imageKey, (id)entry->image, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if (i != n) {
                [entry retain];
                [images removeObjectAtIndex:i - 1];
                [images addObject:entry];
                [entry release];
            }
            return;
        }
        while (images.count && (images.count >= MaxImages || bytes > MaxBytes - cost)) {
            bytes -= [images objectAtIndex:0]->cost;
            [images removeObjectAtIndex:0];
        }
        IDroidWidgetImage *entry = [IDroidWidgetImage new];
        entry->key = [data copy]; // The archive may contain NSMutableData.
        entry->image = CGImageRetain(current);
        entry->cost = cost;
        [images addObject:entry];
        bytes += cost;
        [entry release];
    }
}

static id initWithCoder(id self, SEL sel, NSCoder *coder) {
    id proxy = decodeProxy(self, sel, coder);
    if (!proxy || ![coder containsValueForKey:@"data"]) return proxy;
    id image = getImage(proxy, imageSelector);
    if (!image || CFGetTypeID((CFTypeRef)image) != CGImageGetTypeID()) return proxy;
    NSData *data = [coder decodeObjectOfClass:NSData.class forKey:@"data"];
    if (eligible(data, (CGImageRef)image)) reuseImage(proxy, data, (CGImageRef)image);
    return proxy;
}

static id decodedImage(id self, SEL sel) {
    return objc_getAssociatedObject(self, &imageKey) ?: getImage(self, sel);
}

static BOOL supportsSecureCoding(id self, SEL sel) { return YES; }

static BOOL installWidgetImageCache(void) {
    NSString *name = @"LKCGImageCodingProxy";
    Class base = NSClassFromString(name);
    Class mapped = [NSKeyedUnarchiver classForClassName:name];
    if (!base || (mapped && mapped != base) || ![base conformsToProtocol:@protocol(NSSecureCoding)] ||
        ![base supportsSecureCoding]) return NO;
    SEL init = @selector(initWithCoder:), decoded = NSSelectorFromString(@"decodedObject");
    Method a = class_getInstanceMethod(base, init), b = class_getInstanceMethod(base, decoded);
    Method secure = class_getClassMethod(base, @selector(supportsSecureCoding));
    if (!a || !b || !secure) return NO;
    Class cls = objc_allocateClassPair(base, "IDroidWidgetImageProxy", 0);
    if (!cls) return NO;
    if (!class_addMethod(cls, init, (IMP)initWithCoder, method_getTypeEncoding(a)) ||
        !class_addMethod(cls, decoded, (IMP)decodedImage, method_getTypeEncoding(b)) ||
        !class_addMethod(object_getClass(cls), @selector(supportsSecureCoding),
                         (IMP)supportsSecureCoding, method_getTypeEncoding(secure))) {
        objc_disposeClassPair(cls);
        return NO;
    }
    decodeProxy = (void *)method_getImplementation(a);
    getImage = (void *)method_getImplementation(b);
    imageSelector = decoded;
    images = [NSMutableArray new];
    objc_registerClassPair(cls);
    [NSKeyedUnarchiver setClass:cls forClassName:name];
    // Drop retained snapshots on memory warnings and before protected data locks.
    for (NSString *event in @[@"UIApplicationDidReceiveMemoryWarningNotification",
                              @"UIApplicationProtectedDataWillBecomeUnavailable"]) {
        [NSNotificationCenter.defaultCenter addObserverForName:event object:nil queue:nil
                                                    usingBlock:^(NSNotification *note) {
            @synchronized (images) { [images removeAllObjects]; bytes = 0; }
        }];
    }
    return YES;
}

__attribute__((constructor)) static void configureWidgetImages(void) {
    const char *enable = getenv("IDROID_WIDGET_IMAGE_CACHE");
    if (enable && !strcmp(enable, "1") && !strcmp(getprogname(), "SpringBoard")) {
        @autoreleasepool { installWidgetImageCache(); }
    }
}
