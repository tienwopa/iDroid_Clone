// SPDX-License-Identifier: GPL-3.0-or-later

// The host's end of the display link (kernel/display_link.h): the window the library presents
// the panel's pictures into, and each picture's way to the app as the buffer it was drawn in.
//
// The window is an AImageReader's: a buffer queue this process consumes. The library's swapchain
// on it gives each presented frame as an image whose AHardwareBuffer goes to the app, which
// sets it on its panel layer and says when it is off the screen; then the image goes back to
// the queue. Nothing reads or copies a pixel here.
//
// The app listens on a socket this process (adb's shell user) may not connect to, so a relay
// run as the app's user carries the packets: `relay` is its command line, to which the number
// of the inherited socket is appended.
#pragma once
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImageReader.h>
#include <reims_vgpu.h>

#include <cstdlib>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <array>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "display_link.h"

class DisplayOut {
 public:
  // `say` writes a line of the host's log.
  explicit DisplayOut(void (*say)(const char* fmt, ...)) : say_(say) {}

  bool start(uint32_t width, uint32_t height, const std::string& relay) {
    width_ = width, height_ = height, relay_ = relay;
    reader_ = make_reader(&window_);
    if (!reader_) return false;
    std::thread([this] { link_loop(); }).detach();
    return true;
  }

  ANativeWindow* window() const { return window_; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }

  // Whether the app shows what is presented now.
  bool showing() const { return showing_.load(std::memory_order_relaxed); }

  // A second's count, for the log: frames sent, and since the start.
  void note_presented() { presented_.fetch_add(1, std::memory_order_relaxed); }

 private:
  // 120 Hz presentation with async release-fence feedback can legitimately keep 5-6 images
  // in flight at once (app/jni/display.c caches up to kBuffers = 16).
  static constexpr int32_t kImages = 8;

  AImageReader* make_reader(ANativeWindow** window) {
    uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    const char* readable = std::getenv("IDROID_READABLE_SCANOUT");
    if (readable && std::string(readable) == "1") usage |= AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    AImageReader* reader = nullptr;
    media_status_t result = AImageReader_newWithUsage(static_cast<int32_t>(width_), static_cast<int32_t>(height_),
                                                      AIMAGE_FORMAT_RGBA_8888, usage, kImages, &reader);
    if (result != AMEDIA_OK || !reader) {
      say_("the display: no image reader (%d)", result);
      return nullptr;
    }
    AImageReader_ImageListener listener = {this, [](void* ctx, AImageReader* source) {
                                             static_cast<DisplayOut*>(ctx)->image_available(source);
                                           }};
    if (AImageReader_getWindow(reader, window) != AMEDIA_OK || !*window ||
        AImageReader_setImageListener(reader, &listener) != AMEDIA_OK) {
      say_("the display: cannot set up the image reader");
      AImageReader_delete(reader);
      return nullptr;
    }
    return reader;
  }

  // The old images are still acquired. Once the window thread has destroyed its
  // producer, deleting that reader cannot return them to a live swapchain.
  bool replace_reader() {
    ANativeWindow* next_window = nullptr;
    AImageReader* next = make_reader(&next_window);
    if (!next) return false;
    {
      std::lock_guard<std::mutex> hold(lock_);
      next_reader_ = next;
    }
    const bool replaced = rvg_android_replace_native_window(next_window);
    AImageReader* discard = next;
    {
      std::lock_guard<std::mutex> hold(lock_);
      next_reader_ = nullptr;
      if (replaced) {
        discard = reader_;
        reader_ = next;
        held_count_ = 0;  // AImageReader_delete also deletes each acquired image.
        retired_ = false;
      }
    }
    AImageReader_delete(discard);
    return replaced;
  }

  static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  // The reader's thread: a frame the library presented.
  void image_available(AImageReader* source) {
    std::unique_lock<std::mutex> hold(lock_);
    if (source == reader_ && held_count_ == kImages) {
      // SurfaceFlinger may still be scanning out the oldest image.
      ++waited_;
      image_released_.wait(hold, [&] { return held_count_ < kImages || retired_ || source != reader_; });
    }
    // The new producer may draw before the replacement call returns. Drain its
    // frames while there is no link. Never acquire from the retired reader.
    if (source != next_reader_ && (source != reader_ || retired_)) return;
    AImage* image = nullptr;
    int fence = -1;
    media_status_t r = AImageReader_acquireNextImageAsync(source, &image, &fence);
    if (r != AMEDIA_OK || !image) {
      if (++failures_ <= 5) say_("the display: no image of a presented frame (%d)", r);
      return;
    }
    AHardwareBuffer* buffer = nullptr;
    if (link_ < 0 || !showing_ || AImage_getHardwareBuffer(image, &buffer) != AMEDIA_OK || !buffer) {
      AImage_deleteAsync(image, fence);
      ++dropped_;
      return;
    }
    uint64_t id = 0;
    AHardwareBuffer_getId(buffer, &id);
    bool ok = true;
    if (!sent_.count(id)) {
      AHardwareBuffer_Desc d = {};
      AHardwareBuffer_describe(buffer, &d);
      DisplayPacket p = {kDisplayBuffer, static_cast<uint32_t>(id), static_cast<uint32_t>(id >> 32), d.width,
                         d.height};
      ok = send(link_, &p, sizeof p, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p) &&
           AHardwareBuffer_sendHandleToUnixSocket(buffer, link_) == 0;
      if (ok) sent_.insert(id);
    }
    const uint32_t seq = ++seq_;
    if (ok) {
      DisplayPacket p = {kDisplayFrame, static_cast<uint32_t>(id), static_cast<uint32_t>(id >> 32), seq,
                         (fence >= 0 ? kDisplayAcquireFence : 0u) |
                             (release_fences_ ? kDisplayReleaseFences : 0u)};
      iovec iov = {&p, sizeof p};
      msghdr msg = {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
      if (fence >= 0) {
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        cmsghdr* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fence, sizeof(int));
      }
      ok = sendmsg(link_, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p);
    }
    if (!ok) {
      // An IDBF header may have arrived without its handle. Restart the packet stream.
      shutdown(link_, SHUT_RDWR);
      AImage_deleteAsync(image, fence);
      ++dropped_;
      return;
    }
    if (fence >= 0) close(fence);
    held_[held_count_++] = {seq, image};
    ++frames_;
    const double t = now();
    if (!since_) since_ = t;
    if (t - since_ >= 1.0) {
      say_("the display: %u frames to the app in %.2f s (%u presents asked, %u released, %u dropped, %u waits "
          "for release, %zu held)",
          frames_, t - since_, presented_.exchange(0, std::memory_order_relaxed), released_, dropped_, waited_, held_count_);
      since_ = t, frames_ = released_ = dropped_ = waited_ = 0;
    }
  }

  int open_relay(pid_t& pid) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
      say_("the display: no socket pair (%s)", strerror(errno));
      return -1;
    }
    const std::string command = "exec " + relay_ + " " + std::to_string(sv[1]);
    pid = fork();
    if (pid == 0) {
      fcntl(sv[1], F_SETFD, 0);
      for (int fd = 3; fd < 1024; ++fd)
        if (fd != sv[1]) close(fd);
      execl("/system/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }
    close(sv[1]);
    if (pid < 0) {
      close(sv[0]);
      say_("the display: no relay (%s)", strerror(errno));
      return -1;
    }
    return sv[0];
  }

  int connect_app() {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    constexpr char name[] = IDROID_DISPLAY_LINK_NAME;
    memcpy(address.sun_path + 1, name, sizeof name - 1);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), offsetof(sockaddr_un, sun_path) + sizeof name) == 0) {
      ucred peer{};
      socklen_t len = sizeof peer;
      if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == getuid()) return fd;
      errno = EACCES;
    }
    const int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }

  void link_loop() {
    const bool direct = relay_ == "direct";
    for (;;) {
      pid_t pid = -1;
      const int fd = direct ? connect_app() : open_relay(pid);
      if (fd < 0) {
        if (!direct) return;
        if (errno != ENOENT && errno != ECONNREFUSED && errno != EAGAIN && errno != EINTR) {
          say_("the display: cannot connect to the app (%s)", strerror(errno));
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;
      }
      {
        std::lock_guard<std::mutex> hold(lock_);
        link_ = fd;
      }
      for (;;) {
        DisplayPacket p;
        iovec iov = {&p, sizeof p};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
        msghdr msg = {};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        ssize_t n;
        do n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        while (n < 0 && errno == EINTR);
        int fence = -1;
        size_t descriptors = 0;
        for (cmsghdr* c = n > 0 ? CMSG_FIRSTHDR(&msg) : nullptr; c; c = CMSG_NXTHDR(&msg, c)) {
          if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
          const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
          descriptors += count;
          for (size_t i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof fd);
            if (fence < 0) fence = fd;
            else close(fd);
          }
        }
        const bool received = n == static_cast<ssize_t>(sizeof p) && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
        const bool released = received && p.magic == kDisplayReleased;
        const bool with_fence = released && p.b == kDisplayReleaseFence;
        if (!received || (released && p.b && !with_fence) || descriptors != static_cast<size_t>(with_fence)) {
          if (fence >= 0) close(fence);
          if (n > 0) say_("the display: incomplete release packet");
          break;
        }
        std::lock_guard<std::mutex> hold(lock_);
        if (released) {
          for (size_t i = 0; i < held_count_; ++i) {
            if (held_[i].seq != p.a) continue;
            AImage_deleteAsync(held_[i].image, fence);
            fence = -1;
            held_[i] = held_[--held_count_];
            image_released_.notify_one();
            ++released_;
            break;
          }
        } else if (p.magic == kDisplayShowing) {
          // Older APKs can acknowledge a buffer while SurfaceFlinger still uses it.
          const bool compatible = p.c == kDisplayVersion;
          const bool showing = compatible && p.a != 0;
          if (showing != showing_) say_("the display: the app %s", showing ? "shows it" : "has no surface");
          // Losing the layer does not release submitted images. The app can still acknowledge them.
          release_fences_ = compatible && p.b != 0;
          showing_ = showing;
        }
        if (fence >= 0) close(fence);
      }
      // Wake any producer send before taking its lock and closing the link.
      shutdown(fd, SHUT_RDWR);
      bool retired;
      {
        std::lock_guard<std::mutex> hold(lock_);
        if (showing_) say_("the display: the app is gone");
        link_ = -1;
        showing_ = false;
        release_fences_ = false;
        sent_.clear();
        // Keep unresolved images acquired while this producer still owns the queue.
        retired = retired_ = held_count_ != 0;
        image_released_.notify_one();
      }
      close(fd);
      if (!direct) {
        int status = 0;
        pid_t ended;
        do ended = waitpid(pid, &status, 0);
        while (ended < 0 && errno == EINTR);
        // The relay ends with 0 (this end closed) or 3 (the app went); anything else is a relay
        // that cannot run, or run-as refusing the package.
        if (ended < 0) {
          say_("the display: waiting for the relay failed (%s)", strerror(errno));
          return;
        }
        if (!WIFEXITED(status) || (WEXITSTATUS(status) != 0 && WEXITSTATUS(status) != 3)) {
          say_("the display: the relay cannot run (%s: status %#x); frames go the panel link's way", relay_.c_str(),
              status);
          return;
        }
      }
      if (retired && !replace_reader()) {
        say_("the display: cannot replace the retired queue; frames go the panel link's way");
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }

  void (*say_)(const char* fmt, ...);
  uint32_t width_ = 0, height_ = 0;
  std::string relay_;
  ANativeWindow* window_ = nullptr;  // initial window, for graphics device creation only

  // A new connection sets this only after the previous producer has been retired
  // or replaced. A swap can inspect it while the image callback is sending a fence.
  std::atomic<bool> showing_{false};
  std::atomic<uint32_t> presented_{0};
  std::mutex lock_;  // all below
  AImageReader* reader_ = nullptr;
  AImageReader* next_reader_ = nullptr;
  std::condition_variable image_released_;
  int link_ = -1;
  bool release_fences_ = false;
  bool retired_ = false;
  std::set<uint64_t> sent_;          // the buffers this link's app knows
  struct Held { uint32_t seq; AImage* image; };
  std::array<Held, kImages> held_{};
  size_t held_count_ = 0;
  uint32_t seq_ = 0;
  double since_ = 0;
  uint32_t frames_ = 0, released_ = 0, dropped_ = 0, waited_ = 0, failures_ = 0;
};
