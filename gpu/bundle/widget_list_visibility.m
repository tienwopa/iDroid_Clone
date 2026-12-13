// SPDX-License-Identifier: GPL-3.0-or-later

#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// SpringBoardHome's visibility getter, setter and layout interface were observed
// on iPhone14,7. Its SBHStringFromContentVisibility and SBHContentVisibilityIsVisible
// identify these two states. Forward all other states in their original order.
enum { Hidden = 2, VisibleInTransition = 3 };
enum { IndexedCells = 1, ClearedCells = 2 };
static const uint64_t maxDelayNS = 150000000;
static void (*setVisibility)(UIView *, SEL, NSUInteger);
static NSUInteger (*visibility)(UIView *, SEL);
static UIEdgeInsets (*listInsets)(UIView *, SEL, NSInteger);
static SEL setSelector, getSelector, insetsSelector;
static Class screenClass, scrollClass, linkClass;
static BOOL (*voiceOverRunning)(void), (*switchControlRunning)(void);
static NSMapTable<UIView *, NSNumber *> *deadlines;
static CADisplayLink *displayLink;

// Each indexed request describes the whole desired set. The guest also uses
// mode 2 to clear cells with no index arguments. Keep a copy because callers can reuse them.
@interface IDroidListCells : NSObject {
@public
    NSInteger mode;
    NSIndexSet *visible, *prefetched;
    uint64_t deadline;
    BOOL readsEmpty;
}
@end
@implementation IDroidListCells
- (void)dealloc {
    [visible release];
    [prefetched release];
    [super dealloc];
}
@end
static NSMapTable<UIView *, IDroidListCells *> *cellUpdates;
static SEL cellSetter, modeSelector, visibleSelector, prefetchedSelector;
static NSHashTable<UIView *> *verifiedClears;
static NSIndexSet *emptyIndexes;
static void (*setCells)(UIView *, SEL, NSInteger, NSIndexSet *, NSIndexSet *);
static NSInteger (*cellMode)(UIView *, SEL);
static NSIndexSet *(*visibleIndexes)(UIView *, SEL), *(*prefetchedIndexes)(UIView *, SEL);

static uint64_t monotonicNS(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static BOOL onlyGutterExposed(UIView *list) {
    UIWindow *window = list.window;
    if (!window.windowScene || window.screen != [screenClass mainScreen] ||
        voiceOverRunning() || switchControlRunning()) return NO;
    CGRect viewport = window.bounds;
    CGRect page = [list convertRect:list.bounds toView:window];
    if (viewport.size.width < 200 || fabs(page.size.width - viewport.size.width) > 1 ||
        page.size.height < viewport.size.height * 0.72 ||
        CGRectGetMaxY(page) <= CGRectGetMinY(viewport) ||
        CGRectGetMinY(page) >= CGRectGetMaxY(viewport)) return NO;
    CGRect inside = CGRectIntersection(viewport, page);
    CGFloat width = CGRectIsNull(inside) ? 0 : inside.size.width;
    // In the measured drag the adjoining list exposed 2.67–5.33 points.
    // Keep half the layout's own margin for drawing and cap the deferral at 10 pt.
    if (width > 10 || CGRectGetMidX(page) == CGRectGetMidX(viewport)) return NO;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    UIEdgeInsets insets = listInsets(list, insetsSelector, window.windowScene.interfaceOrientation);
#pragma clang diagnostic pop
    CGFloat margin = CGRectGetMidX(page) < CGRectGetMidX(viewport) ? insets.right : insets.left;
    if (!isfinite(margin) || width >= margin * 0.5) return NO;
    for (UIView *parent = list.superview; parent; parent = parent.superview) {
        if ([parent isKindOfClass:scrollClass] && [(UIScrollView *)parent isTracking]) return YES;
    }
    return NO;
}

static void stopWatchingIfIdle(void) {
    if (!displayLink || deadlines.keyEnumerator.nextObject || cellUpdates.keyEnumerator.nextObject) return;
    // NSMapTable can still include a dead weak key in its count.
    [deadlines removeAllObjects];
    [cellUpdates removeAllObjects];
    [displayLink invalidate];
    [displayLink release];
    displayLink = nil;
}

static BOOL hasRoom(NSMapTable *map) {
    return map.count < 4 || map.keyEnumerator.allObjects.count < 4;
}

// A clear may be read immediately and superseded by an offscreen prefetch.
// Learn its two derived answers on the actual list before eliding that clear.
static void materializeCells(UIView *list, SEL setter, NSInteger mode, NSIndexSet *visible, NSIndexSet *prefetched) {
    setCells(list, setter, mode, visible, prefetched);
    if (mode != ClearedCells || visible || prefetched || !verifiedClears) return;
    if ([cellUpdates objectForKey:list] || cellMode(list, modeSelector) != ClearedCells) {
        [verifiedClears removeObject:list];
        return;
    }
    NSIndexSet *shown = visibleIndexes(list, visibleSelector);
    NSIndexSet *ahead = prefetchedIndexes(list, prefetchedSelector);
    if ([shown isKindOfClass:NSIndexSet.class] && !shown.count &&
        [ahead isKindOfClass:NSIndexSet.class] && !ahead.count)
        [verifiedClears addObject:list];
    else
        [verifiedClears removeObject:list];
}

static void publishCells(UIView *list) {
    IDroidListCells *update = [[cellUpdates objectForKey:list] retain];
    if (!update) return;
    // The setter reads the old, materialized state while applying the new one.
    [cellUpdates removeObjectForKey:list];
    materializeCells(list, cellSetter, update->mode, update->visible, update->prefetched);
    [update release];
}

static void publishTransition(UIView *list) {
    [deadlines removeObjectForKey:list];
    publishCells(list);
    setVisibility(list, setSelector, VisibleInTransition);
}

@interface IDroidListVisibility : NSObject
+ (void)refresh:(CADisplayLink *)sender;
@end

@implementation IDroidListVisibility
+ (void)refresh:(CADisplayLink *)sender {
    (void)sender;
    // A list or its window can disappear while the finger is down. Keep lists
    // weak and take a snapshot because invoking the setter may reenter this hook.
    NSArray *lists = deadlines.keyEnumerator.allObjects;
    NSArray *cells = cellUpdates.keyEnumerator.allObjects;
    uint64_t now = monotonicNS();
    for (UIView *list in cells) {
        IDroidListCells *update = [cellUpdates objectForKey:list];
        if (update && (now >= update->deadline || !onlyGutterExposed(list))) publishCells(list);
    }
    for (UIView *list in lists) {
        NSNumber *deadline = [deadlines objectForKey:list];
        if (deadline && (now >= deadline.unsignedLongLongValue || !onlyGutterExposed(list)))
            publishTransition(list);
    }
    stopWatchingIfIdle();
}
@end

static BOOL watch(UIView *list) {
    if (!displayLink) {
        displayLink = [[linkClass displayLinkWithTarget:IDroidListVisibility.class
                                              selector:@selector(refresh:)] retain];
        displayLink.preferredFramesPerSecond = list.window.screen.maximumFramesPerSecond;
        [displayLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    }
    return displayLink != nil;
}

// During prefetch the list reads its requested state back. On this firmware
// indexed mode and both supplied, non-nil index sets read back unchanged.
// A clear returns two empty sets on the measured lists. Other nil arguments
// still require the native setter and getter to produce the derived answer.
static IDroidListCells *requestedCells(UIView *list) {
    if (![NSThread isMainThread]) return nil;
    return [cellUpdates objectForKey:list];
}

static NSInteger requestedCellMode(UIView *list, SEL sel) {
    IDroidListCells *update = requestedCells(list);
    if (update && (update->mode == IndexedCells || update->readsEmpty)) return update->mode;
    if (update) publishCells(list);
    return cellMode(list, sel);
}
static NSIndexSet *requestedVisibleIndexes(UIView *list, SEL sel) {
    IDroidListCells *update = requestedCells(list);
    if (update && update->readsEmpty) return emptyIndexes;
    if (update && update->mode == IndexedCells && update->visible) return [[update->visible retain] autorelease];
    if (update) publishCells(list);
    return visibleIndexes(list, sel);
}
static NSIndexSet *requestedPrefetchedIndexes(UIView *list, SEL sel) {
    IDroidListCells *update = requestedCells(list);
    if (update && update->readsEmpty) return emptyIndexes;
    if (update && update->mode == IndexedCells && update->prefetched) return [[update->prefetched retain] autorelease];
    if (update) publishCells(list);
    return prefetchedIndexes(list, sel);
}

static void requestCells(UIView *list, SEL sel, NSInteger mode, NSIndexSet *visible, NSIndexSet *prefetched) {
    if (![NSThread isMainThread]) {
        setCells(list, sel, mode, visible, prefetched);
        return;
    }
    IDroidListCells *update = [cellUpdates objectForKey:list];
    BOOL complete = (mode == ClearedCells && !visible && !prefetched) ||
                    (mode == IndexedCells && (!visible || [visible isKindOfClass:NSIndexSet.class]) &&
                     (!prefetched || [prefetched isKindOfClass:NSIndexSet.class]));
    if (complete && (update || hasRoom(cellUpdates)) && onlyGutterExposed(list) && watch(list)) {
        uint64_t now = monotonicNS();
        if (!update) {
            update = [[[IDroidListCells alloc] init] autorelease];
            update->deadline = now + maxDelayNS;
            [cellUpdates setObject:update forKey:list];
        }
        NSIndexSet *a = [visible copy], *b = [prefetched copy];
        [update->visible release];
        [update->prefetched release];
        update->visible = a;
        update->prefetched = b;
        update->mode = mode;
        update->readsEmpty = mode == ClearedCells && [verifiedClears containsObject:list];
        if (now >= update->deadline) publishCells(list);
        return;
    }
    if (update) {
        if (complete) [cellUpdates removeObjectForKey:list];  // superseded by this complete request
        else publishCells(list);
        stopWatchingIfIdle();
    }
    materializeCells(list, sel, mode, visible, prefetched);
}

static void requestVisibility(UIView *list, SEL selector, NSUInteger mode) {
    if (![NSThread isMainThread]) {
        setVisibility(list, selector, mode);
        return;
    }
    NSNumber *deadline = [deadlines objectForKey:list];
    if (deadline) {
        if (mode == Hidden) {
            [deadlines removeObjectForKey:list];
        } else {
            if (mode == VisibleInTransition && monotonicNS() < deadline.unsignedLongLongValue &&
                onlyGutterExposed(list)) return;
            publishTransition(list);
        }
        stopWatchingIfIdle();
        if (mode == VisibleInTransition) return;
    }
    if (mode == VisibleInTransition && hasRoom(deadlines) &&
        visibility(list, getSelector) == Hidden && onlyGutterExposed(list) && watch(list)) {
        [deadlines setObject:@(monotonicNS() + maxDelayNS) forKey:list];
        return;
    }
    if (mode != Hidden && [cellUpdates objectForKey:list] &&
        (mode != VisibleInTransition || !onlyGutterExposed(list))) publishCells(list);
    setVisibility(list, selector, mode);
}

static IMP replaceOnList(Class cls, Method method, IMP replacement) {
    IMP original = method_getImplementation(method);
    if (!class_addMethod(cls, method_getName(method), replacement, method_getTypeEncoding(method)))
        method_setImplementation(method, replacement);
    return original;
}

__attribute__((constructor)) static void configureListVisibility(void) {
    const char *enable = getenv("IDROID_WIDGET_LIST_VISIBILITY");
    if (!enable || strcmp(enable, "1") || strcmp(getprogname(), "SpringBoard")) return;
    @autoreleasepool {
        // The Metal bundle also loads in processes that do not link UIKit.
        // Resolve its classes and accessibility queries only inside SpringBoard.
        screenClass = NSClassFromString(@"UIScreen");
        scrollClass = NSClassFromString(@"UIScrollView");
        linkClass = NSClassFromString(@"CADisplayLink");
        voiceOverRunning = dlsym(RTLD_DEFAULT, "UIAccessibilityIsVoiceOverRunning");
        switchControlRunning = dlsym(RTLD_DEFAULT, "UIAccessibilityIsSwitchControlRunning");
        if (!screenClass || !scrollClass || !linkClass || !voiceOverRunning || !switchControlRunning) return;
        Class cls = NSClassFromString(@"SBIconListView");
        setSelector = NSSelectorFromString(@"setContentVisibility:");
        getSelector = NSSelectorFromString(@"contentVisibility");
        insetsSelector = NSSelectorFromString(@"layoutInsetsForOrientation:");
        Method setter = class_getInstanceMethod(cls, setSelector);
        Method getter = class_getInstanceMethod(cls, getSelector);
        Method layout = class_getInstanceMethod(cls, insetsSelector);
        if (!setter || !getter || !layout || strcmp(method_getTypeEncoding(setter), "v24@0:8Q16") ||
            strcmp(method_getTypeEncoding(getter), "Q16@0:8") || method_getNumberOfArguments(layout) != 3) return;
        char type[128], arg[16];
        method_getReturnType(layout, type, sizeof type);
        method_getArgumentType(layout, 2, arg, sizeof arg);
        if (strcmp(type, @encode(UIEdgeInsets)) || (strcmp(arg, "q") && strcmp(arg, "Q"))) return;
        listInsets = (void *)method_getImplementation(layout);
        visibility = (void *)method_getImplementation(getter);
        deadlines = [[NSMapTable weakToStrongObjectsMapTable] retain];
        // If another firmware inherits this method, override only the list class.
        setVisibility = (void *)replaceOnList(cls, setter, (IMP)requestVisibility);

        cellSetter = NSSelectorFromString(@"setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:");
        Method cells = class_getInstanceMethod(cls, cellSetter);
        Method mode = class_getInstanceMethod(cls, NSSelectorFromString(@"cellVisibility"));
        Method shown = class_getInstanceMethod(cls, NSSelectorFromString(@"visibleGridCellIndexes"));
        Method prefetched = class_getInstanceMethod(cls, NSSelectorFromString(@"prefetchedGridCellIndexes"));
        if (!cells || !mode || !shown || !prefetched ||
            strcmp(method_getTypeEncoding(cells), "v40@0:8q16@24@32") ||
            strcmp(method_getTypeEncoding(mode), "q16@0:8") ||
            strcmp(method_getTypeEncoding(shown), "@16@0:8") ||
            strcmp(method_getTypeEncoding(prefetched), "@16@0:8")) return;
        cellUpdates = [[NSMapTable weakToStrongObjectsMapTable] retain];
        modeSelector = method_getName(mode);
        visibleSelector = method_getName(shown);
        prefetchedSelector = method_getName(prefetched);
        verifiedClears = [[NSHashTable weakObjectsHashTable] retain];
        emptyIndexes = [NSIndexSet new];
        cellMode = (void *)replaceOnList(cls, mode, (IMP)requestedCellMode);
        visibleIndexes = (void *)replaceOnList(cls, shown, (IMP)requestedVisibleIndexes);
        prefetchedIndexes = (void *)replaceOnList(cls, prefetched, (IMP)requestedPrefetchedIndexes);
        setCells = (void *)replaceOnList(cls, cells, (IMP)requestCells);
    }
}
