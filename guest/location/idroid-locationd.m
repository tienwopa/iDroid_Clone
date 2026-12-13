// SPDX-License-Identifier: GPL-3.0-or-later

// Android's location, as iOS's: hands the fixes the app gets from Android's LocationManager
// to locationd, which gives them to iOS's apps as the phone's own.
//
// The app (app/src/.../Location.java) writes the latest fix to kFix, one line of text,
// replaced whole (written beside it and renamed):
//   2 SEQ TIME LATITUDE LONGITUDE ALTITUDE HACC VACC SPEED COURSE
// TIME is when Android measured it (milliseconds since 1970); degrees, metres, metres a second
// and degrees from north; a negative accuracy, speed or course is unknown (an unknown altitude
// goes with a negative VACC). SEQ grows with each line. When the app stops collecting, or has
// no permission, the line is "0 SEQ": the simulated location ends.
//
// There is no GPS behind the firmware's own path (AppleSPU and the sensor hub), so the fixes
// go in as simulated ones: CLSimulationManager, CoreLocation's private class that Xcode's
// Simulate Location reaches through the developer disk image's service. locationd takes it
// from a process with com.apple.locationd.simulation (entitlements.plist).
//
// locationd runs on demand (tools/fwprep/launchd.go). Until the first fix, this daemon does
// not talk to it, so a phone without location permission for the app starts no locationd for
// it.
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static const char kFix[] = "/private/var/idroid/location";

// CoreLocation's private interface, looked up when used: a firmware that lacks any of it is
// said in the log, not a crash.
@interface NSObject (IDroidSimulation)
- (void)stopLocationSimulation;
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation*)location;
- (void)flush;
- (void)startLocationSimulation;
@end

static NSObject* g_simulation;
static long long g_seq = -1;
static CLLocation* g_last;      // the fix locationd simulates now
static NSDate* g_last_at;
static CLLocation* g_pending;   // a newer fix held back (too near g_last), delivered once g_last ages

// A fix replaces the simulated one only when it has moved, or the one simulated has aged:
// every replacement stops and restarts locationd's simulation, which its clients see as the
// location going away and coming back, and Android gives a fix a second.
static const CLLocationDistance kMinMove = 10;  // metres, as the app's (Location.MIN_METRES)
static const NSTimeInterval kMaxAge = 60;       // seconds

static NSObject* simulation(void) {
  if (g_simulation) return g_simulation;
  // Location Services is the user's switch (Settings > Privacy): never turned here. Off, iOS's
  // apps get no fix, simulated or not; said in the log once.
  if (![CLLocationManager locationServicesEnabled])
    fprintf(stderr, "idroid-locationd: Location Services is off in iOS Settings; apps get no location\n");
  Class cls = NSClassFromString(@"CLSimulationManager");
  SEL needed[] = {@selector(stopLocationSimulation), @selector(clearSimulatedLocations),
                  @selector(appendSimulatedLocation:), @selector(flush), @selector(startLocationSimulation)};
  if (!cls) {
    fprintf(stderr, "idroid-locationd: CoreLocation has no CLSimulationManager\n");
    return nil;
  }
  for (size_t i = 0; i < sizeof needed / sizeof *needed; ++i) {
    if (![cls instancesRespondToSelector:needed[i]]) {
      fprintf(stderr, "idroid-locationd: CLSimulationManager has no %s\n", sel_getName(needed[i]));
      return nil;
    }
  }
  g_simulation = [[cls alloc] init];
  return g_simulation;
}

typedef enum { kNothing, kNewFix, kOff } Read;

// What kFix says, if it is new: kNewFix with a fix, kOff when the app has no fix any more,
// kNothing when it is unchanged, unreadable, or the line handled last.
static Read read_fix(long long* seq, double* at, double v[7]) {
  // The file is replaced whole for each fix: one unchanged since the last look is not read.
  static struct timespec seen;
  static off_t seen_size = -1;
  struct stat st;
  if (stat(kFix, &st) != 0) return kNothing;
  if (st.st_mtimespec.tv_sec == seen.tv_sec && st.st_mtimespec.tv_nsec == seen.tv_nsec && st.st_size == seen_size)
    return kNothing;
  seen = st.st_mtimespec;
  seen_size = st.st_size;
  FILE* f = fopen(kFix, "r");
  if (!f) return kNothing;
  int version = -1;
  int n = fscanf(f, "%d %lld", &version, seq);
  if (n == 2 && version == 2)
    n += fscanf(f, "%lf %lf %lf %lf %lf %lf %lf %lf", at, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]);
  fclose(f);
  if (n < 2 || *seq == g_seq) return kNothing;
  if (version == 0) return kOff;
  if (version != 2 || n != 10) return kNothing;
  if (!(v[0] >= -90 && v[0] <= 90 && v[1] >= -180 && v[1] <= 180)) return kNothing;
  return kNewFix;
}

static void simulate(NSObject* sim, CLLocation* fix) {
  // As the developer tools do for each new place: the last one goes, this one comes.
  [sim stopLocationSimulation];
  [sim clearSimulatedLocations];
  [sim appendSimulatedLocation:fix];
  [sim flush];
  [sim startLocationSimulation];
  g_last = fix;
  g_last_at = [NSDate date];
  g_pending = nil;
}

static void deliver(void) {
  long long seq;
  double at = 0, v[7];
  Read r = read_fix(&seq, &at, v);
  if (r == kNothing) {
    // A fix held back because it was near the last is delivered once the last has aged.
    if (g_pending && g_simulation && -[g_last_at timeIntervalSinceNow] >= kMaxAge) simulate(g_simulation, g_pending);
    return;
  }
  g_seq = seq;
  if (r == kOff) {
    g_pending = nil;
    if (g_last && g_simulation) {
      [g_simulation stopLocationSimulation];
      [g_simulation clearSimulatedLocations];
      [g_simulation flush];
      fprintf(stderr, "idroid-locationd: no fix from the app; simulation ended\n");
    }
    g_last = nil;
    g_last_at = nil;
    return;
  }
  NSObject* sim = simulation();
  if (!sim) return;  // said once in the log; the next fix tries again
  NSDate* when = at > 0 ? [NSDate dateWithTimeIntervalSince1970:at / 1000] : [NSDate date];
  CLLocation* fix = [[CLLocation alloc] initWithCoordinate:CLLocationCoordinate2DMake(v[0], v[1])
                                                  altitude:v[2]
                                        horizontalAccuracy:v[3] >= 0 ? v[3] : 65
                                          verticalAccuracy:v[4]
                                                    course:v[6]
                                                     speed:v[5]
                                                 timestamp:when];
  if (g_last && [fix distanceFromLocation:g_last] < kMinMove && -[g_last_at timeIntervalSinceNow] < kMaxAge) {
    g_pending = fix;  // the same place for now: locationd keeps what it has
    return;
  }
  BOOL first = g_last == nil;
  simulate(sim, fix);
  if (first) fprintf(stderr, "idroid-locationd: fix delivered (seq %lld)\n", seq);
}

int main(void) {
  @autoreleasepool {
    fprintf(stderr, "idroid-locationd: watching %s\n", kFix);
    dispatch_queue_t q = dispatch_queue_create("dev.idroid.location", DISPATCH_QUEUE_SERIAL);
    // The app asks Android for a fix a second. A sleeping thread, not a dispatch timer
    // source: those never fired on the device (04fc150).
    [NSThread detachNewThreadWithBlock:^{
      fprintf(stderr, "idroid-locationd: polling\n");
      for (;;) {
        dispatch_sync(q, ^{
          @autoreleasepool {
            deliver();
          }
        });
        sleep(1);
      }
    }];
    dispatch_main();
  }
}
