// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise visibility delivery in a standalone guest without a window server.
#import "../bundle/widget_list_visibility.m"
#include <assert.h>
#include <stdio.h>

static BOOL tracking, accessibility;
static NSUInteger transitions[16], calls, invalidations;

@interface TestWindow : NSObject
@end
@implementation TestWindow
+ (id)mainScreen { return self; }
+ (NSInteger)maximumFramesPerSecond { return 120; }
- (id)screen { return self.class; }
- (id)windowScene { return self; }
- (NSInteger)interfaceOrientation { return UIInterfaceOrientationPortrait; }
- (CGRect)bounds { return CGRectMake(0, 0, 390, 844); }
- (BOOL)isTracking { return tracking; }
- (id)superview { return nil; }
@end

@interface TestList : NSObject {
@public CGFloat x; NSUInteger state;
    BOOL returnsEmpty;
    NSInteger cellsMode;
    NSIndexSet *shown, *ahead;
}
@end
static TestWindow *window;
@implementation TestList
- (id)init {
    if ((self = [super init])) { x = -387; state = Hidden; }
    return self;
}
- (id)window { return window; }
- (id)superview { return window; }
- (CGRect)bounds { return CGRectMake(0, 0, 390, 965); }
- (CGRect)convertRect:(CGRect)r toView:(id)view { return CGRectOffset(r, x, 0); }
- (void)dealloc { [shown release]; [ahead release]; [super dealloc]; }
@end

@interface TestLink : NSObject
@end
@implementation TestLink
+ (id)displayLinkWithTarget:(id)target selector:(SEL)sel { return [[[self alloc] init] autorelease]; }
- (void)setPreferredFramesPerSecond:(NSInteger)fps { assert(fps == 120); }
- (void)addToRunLoop:(NSRunLoop *)loop forMode:(NSString *)mode { assert(loop == NSRunLoop.mainRunLoop); }
- (void)invalidate { ++invalidations; }
@end

static BOOL accessibilityEnabled(void) { return accessibility; }
static NSUInteger get(UIView *list, SEL ignored) { return ((TestList *)list)->state; }
static UIEdgeInsets margins(UIView *list, SEL sel, NSInteger orientation) {
    assert(orientation == UIInterfaceOrientationPortrait);
    return (UIEdgeInsets){0, 28, 0, 28};
}
static void set(UIView *list, SEL ignored, NSUInteger mode) {
    assert(calls < sizeof transitions / sizeof transitions[0]);
    transitions[calls++] = mode;
    ((TestList *)list)->state = mode;
}
static void request(TestList *list, NSUInteger mode) { requestVisibility((UIView *)list, setSelector, mode); }

static NSUInteger cellCalls;
static NSInteger getMode(UIView *list, SEL sel) { return ((TestList *)list)->cellsMode; }
static NSIndexSet *getShown(UIView *list, SEL sel) { return ((TestList *)list)->shown; }
static NSIndexSet *getAhead(UIView *list, SEL sel) { return ((TestList *)list)->ahead; }
static void applyCells(UIView *page, SEL sel, NSInteger mode, NSIndexSet *visible, NSIndexSet *prefetched) {
    TestList *list = (TestList *)page;
    assert(![cellUpdates objectForKey:page]);
    assert(requestedCellMode(page, NULL) == list->cellsMode);
    ++cellCalls;
    list->cellsMode = mode;
    NSIndexSet *a = [visible copy], *b = [prefetched copy];
    [list->shown release];
    [list->ahead release];
    list->shown = !a && list->returnsEmpty && mode == ClearedCells ? [NSIndexSet new] : a;
    list->ahead = b ? b : [NSIndexSet new];  // A derived value when the argument was nil.
}

static void checkClearReadback(void) {
    verifiedClears = [[NSHashTable weakObjectsHashTable] retain];
    emptyIndexes = [NSIndexSet new];
    TestList *list = [TestList new];
    UIView *page = (UIView *)list;
    NSUInteger before = cellCalls;
    list->returnsEmpty = YES;
    requestCells(page, NULL, ClearedCells, nil, nil);
    assert(requestedCellMode(page, NULL) == ClearedCells && cellCalls == before + 1);
    assert([verifiedClears containsObject:page]);

    requestCells(page, NULL, ClearedCells, nil, nil);
    assert(requestedCellMode(page, NULL) == ClearedCells);
    assert([requestedVisibleIndexes(page, NULL) isEqual:emptyIndexes]);
    assert([requestedPrefetchedIndexes(page, NULL) isEqual:emptyIndexes] && cellCalls == before + 1);
    NSIndexSet *one = [NSIndexSet indexSetWithIndex:1];
    requestCells(page, NULL, IndexedCells, one, emptyIndexes);
    list->x = -350;
    [IDroidListVisibility refresh:nil];
    assert(cellCalls == before + 2 && [list->shown isEqual:one]);

    // If this list starts returning nil, the next delayed read must ask it again.
    list->returnsEmpty = NO;
    requestCells(page, NULL, ClearedCells, nil, nil);
    assert(![verifiedClears containsObject:page]);
    list->x = -387;
    requestCells(page, NULL, ClearedCells, nil, nil);
    assert(requestedVisibleIndexes(page, NULL) == nil && cellCalls == before + 4);
    [list release];
    [IDroidListVisibility refresh:nil];
    [verifiedClears release];
    verifiedClears = nil;
    [emptyIndexes release];
    emptyIndexes = nil;
}

static void checkCells(void) {
    setCells = applyCells; cellMode = getMode;
    visibleIndexes = getShown; prefetchedIndexes = getAhead;
    cellUpdates = [[NSMapTable weakToStrongObjectsMapTable] retain];
    TestList *list = [TestList new];
    UIView *page = (UIView *)list;
    NSMutableIndexSet *mutable = [NSMutableIndexSet indexSetWithIndex:2];
    NSIndexSet *empty = [NSIndexSet indexSet], *five = [NSIndexSet indexSetWithIndex:5];
    requestCells(page, NULL, IndexedCells, mutable, empty);
    [mutable addIndex:7];
    NSIndexSet *first = requestedVisibleIndexes(page, NULL);
    assert(first.count == 1 && [first containsIndex:2] && !cellCalls);
    requestCells(page, NULL, IndexedCells, five, empty);
    assert(requestedCellMode(page, NULL) == IndexedCells && [requestedVisibleIndexes(page, NULL) isEqual:five]);
    assert([requestedPrefetchedIndexes(page, NULL) isEqual:empty] && !cellCalls);
    list->x = -350;
    [IDroidListVisibility refresh:nil];
    assert(cellCalls == 1 && [list->shown isEqual:five] && first.count == 1 && !displayLink);

    list->x = -387;
    requestCells(page, NULL, IndexedCells, five, nil);
    assert(requestedPrefetchedIndexes(page, NULL) == list->ahead && list->ahead.count == 0 && cellCalls == 2);
    requestCells(page, NULL, ClearedCells, nil, nil);
    // A mode with derived indexes is materialized on the first read.
    assert(requestedCellMode(page, NULL) == ClearedCells && cellCalls == 3);
    requestCells(page, NULL, IndexedCells, five, empty);
    requestCells(page, NULL, 7, empty, five);
    assert(cellCalls == 5 && list->cellsMode == 7);

    requestCells(page, NULL, IndexedCells, five, empty);
    list->x = -350;
    requestCells(page, NULL, IndexedCells, empty, five);
    assert(cellCalls == 6 && !list->shown.count && [list->ahead isEqual:five] && !displayLink);
    list->x = -387;
    requestCells(page, NULL, IndexedCells, five, empty);
    IDroidListCells *pending = [cellUpdates objectForKey:page];
    assert(pending);
    pending->deadline = 0;
    [IDroidListVisibility refresh:nil];
    assert(cellCalls == 7 && !cellUpdates.count && !displayLink);
    [list release];
    checkClearReadback();
    [cellUpdates release];
}

int main(void) {
    @autoreleasepool {
        window = [TestWindow new];
        screenClass = scrollClass = TestWindow.class;
        linkClass = TestLink.class;
        voiceOverRunning = switchControlRunning = accessibilityEnabled;
        visibility = get; listInsets = margins; setVisibility = set;
        deadlines = [[NSMapTable weakToStrongObjectsMapTable] retain];
        tracking = YES;
        TestList *list = [TestList new];

        request(list, VisibleInTransition);
        request(list, VisibleInTransition);
        [IDroidListVisibility refresh:nil];
        assert(!calls && deadlines.count == 1 && displayLink);
        request(list, Hidden);
        assert(calls == 1 && transitions[0] == Hidden && !displayLink && !deadlines.count);

        request(list, VisibleInTransition);
        request(list, 0);  // A committed visible state follows the pending transition.
        assert(calls == 3 && transitions[1] == VisibleInTransition && transitions[2] == 0);
        request(list, Hidden);
        request(list, VisibleInTransition);
        list->x = -350;
        [IDroidListVisibility refresh:nil];
        [IDroidListVisibility refresh:nil];
        assert(calls == 5 && list->state == VisibleInTransition && !displayLink);

        list->x = -387;
        request(list, Hidden);
        request(list, VisibleInTransition);
        tracking = NO;
        [IDroidListVisibility refresh:nil];
        assert(calls == 7 && list->state == VisibleInTransition && !displayLink);

        tracking = YES;
        accessibility = YES;
        request(list, Hidden);
        request(list, VisibleInTransition);
        assert(calls == 9 && !displayLink);
        accessibility = NO;
        request(list, Hidden);
        request(list, VisibleInTransition);
        [deadlines setObject:@0 forKey:(UIView *)list];
        [IDroidListVisibility refresh:nil];
        assert(calls == 11 && list->state == VisibleInTransition && !displayLink);

        request(list, Hidden);
        TestList *removed = [TestList new];
        request(removed, VisibleInTransition);
        [removed release];
        [list release];
        [IDroidListVisibility refresh:nil];
        assert(calls == 12 && !displayLink && invalidations == 6);
        checkCells();
        [deadlines release];
        [window release];
        puts("PASS list visibility, cell coalescing, index snapshots, native readback and weak ownership");
    }
    return 0;
}
