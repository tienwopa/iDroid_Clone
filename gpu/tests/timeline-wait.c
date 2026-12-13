// SPDX-License-Identifier: GPL-3.0-or-later
// Android device regression for the bundled Turnip timeline implementation.
// Build with the NDK arm64 clang and -ldl. Run as the app uid with the APK's
// extracted library directory (including trailing slash) as argv[1].
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed at %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define LOAD(name) PFN_vk##name name = (PFN_vk##name)get(instance, "vk" #name); CHECK(name)
enum { COUNT = 12 };
static VkDevice device;
static VkSemaphore sems[COUNT];
static PFN_vkWaitSemaphores wait_semaphores;

struct watch {
    VkSemaphoreWaitInfo info;
    VkResult result;
    pthread_barrier_t *gate;
};

static void *watch(void *arg) {
    struct watch *w = arg;
    if (w->gate) pthread_barrier_wait(w->gate);
    w->result = wait_semaphores(device, &w->info, 3000000000ull);
    return NULL;
}

static void interrupt_wait(int signo) { (void)signo; }

struct counter_reader {
    PFN_vkGetSemaphoreCounterValue get;
    atomic_int stop;
};

static void *read_counters(void *arg) {
    struct counter_reader *reader = arg;
    uint64_t previous[COUNT] = {0};
    do {
        for (unsigned i = 0; i < COUNT; ++i) {
            uint64_t value;
            CHECK(reader->get(device, sems[i], &value) == VK_SUCCESS);
            CHECK(value >= previous[i] && value <= 97);
            previous[i] = value;
        }
    } while (!atomic_load_explicit(&reader->stop, memory_order_relaxed));
    return NULL;
}

// Several waiters can link the same timeline more than once. Race registration
// against host signals and interrupt ppoll while other values remain pending.
static void test_concurrent_waits(PFN_vkSignalSemaphore signal_semaphore, PFN_vkGetSemaphoreCounterValue get) {
    enum { WORKERS = 8 };
    struct sigaction sa = {0}, old;
    sa.sa_handler = interrupt_wait;
    sigemptyset(&sa.sa_mask);
    CHECK(sigaction(SIGUSR1, &sa, &old) == 0);
    pthread_barrier_t gate;
    CHECK(!pthread_barrier_init(&gate, NULL, WORKERS + 1));
    struct counter_reader reader = {.get = get};
    atomic_init(&reader.stop, 0);
    pthread_t reading;
    CHECK(!pthread_create(&reading, NULL, read_counters, &reader));
    for (unsigned round = 0; round < 96; ++round) {
        const unsigned sizes[] = {2, 8, COUNT};
        unsigned n = sizes[round % 3];
        uint64_t values[COUNT];
        VkSemaphore targets[COUNT];
        for (unsigned i = 0; i < n; ++i) {
            targets[i] = sems[(i + round) % COUNT];
            values[i] = round + 2;
        }
        if (round % 2) targets[n - 1] = targets[0];
        VkSemaphoreWaitInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .flags = VK_SEMAPHORE_WAIT_ANY_BIT, .semaphoreCount = n, .pSemaphores = targets, .pValues = values};
        struct watch watchers[WORKERS];
        pthread_t threads[WORKERS];
        for (unsigned i = 0; i < WORKERS; ++i) {
            watchers[i] = (struct watch){.info = info, .gate = &gate};
            CHECK(!pthread_create(&threads[i], NULL, watch, &watchers[i]));
        }
        pthread_barrier_wait(&gate);
        if (round % 3) usleep(1000);
        for (unsigned i = 0; i < WORKERS; ++i) CHECK(!pthread_kill(threads[i], SIGUSR1));
        VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
            .semaphore = targets[n - 1], .value = round + 2};
        CHECK(signal_semaphore(device, &signal) == VK_SUCCESS);
        for (unsigned i = 0; i < WORKERS; ++i) {
            CHECK(!pthread_join(threads[i], NULL));
            CHECK(watchers[i].result == VK_SUCCESS);
        }
    }
    atomic_store_explicit(&reader.stop, 1, memory_order_relaxed);
    CHECK(!pthread_join(reading, NULL));
    CHECK(!pthread_barrier_destroy(&gate));
    CHECK(sigaction(SIGUSR1, &old, NULL) == 0);
}

static void test_submit_dependencies(VkInstance instance, PFN_vkGetInstanceProcAddr get,
                                     VkPhysicalDevice gpu, VkQueue queue, int sync_files) {
    LOAD(GetPhysicalDeviceMemoryProperties); LOAD(CreateBuffer); LOAD(GetBufferMemoryRequirements);
    LOAD(AllocateMemory); LOAD(BindBufferMemory); LOAD(MapMemory); LOAD(UnmapMemory);
    LOAD(CreateCommandPool); LOAD(AllocateCommandBuffers); LOAD(BeginCommandBuffer);
    LOAD(CmdFillBuffer); LOAD(CmdCopyBuffer); LOAD(EndCommandBuffer); LOAD(QueueSubmit);
    LOAD(CreateSemaphore); LOAD(CreateFence); LOAD(ResetFences); LOAD(WaitForFences);
    LOAD(DestroyBuffer); LOAD(FreeMemory); LOAD(DestroySemaphore); LOAD(DestroyCommandPool); LOAD(DestroyFence);
    VkBufferCreateInfo bc = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 512,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buffer;
    CHECK(CreateBuffer(device, &bc, NULL, &buffer) == VK_SUCCESS);
    VkMemoryRequirements needs;
    GetBufferMemoryRequirements(device, buffer, &needs);
    VkPhysicalDeviceMemoryProperties props;
    GetPhysicalDeviceMemoryProperties(gpu, &props);
    uint32_t mem = 0;
    VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    while (mem < props.memoryTypeCount && (!(needs.memoryTypeBits & (1u << mem)) ||
           (props.memoryTypes[mem].propertyFlags & required) != required)) ++mem;
    CHECK(mem < props.memoryTypeCount);
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = needs.size, .memoryTypeIndex = mem};
    VkDeviceMemory memory;
    void *mapping;
    CHECK(AllocateMemory(device, &alloc, NULL, &memory) == VK_SUCCESS);
    CHECK(BindBufferMemory(device, buffer, memory, 0) == VK_SUCCESS);
    CHECK(MapMemory(device, memory, 0, 512, 0, &mapping) == VK_SUCCESS);
    VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
    VkCommandPool pool;
    CHECK(CreateCommandPool(device, &pc, NULL, &pool) == VK_SUCCESS);
    VkCommandBuffer cmd[2];
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
    CHECK(AllocateCommandBuffers(device, &ca, cmd) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(BeginCommandBuffer(cmd[0], &begin) == VK_SUCCESS);
    CmdFillBuffer(cmd[0], buffer, 0, 256, 0x50495845);
    CHECK(EndCommandBuffer(cmd[0]) == VK_SUCCESS);
    CHECK(BeginCommandBuffer(cmd[1], &begin) == VK_SUCCESS);
    VkBufferCopy copy = {.srcOffset = 0, .dstOffset = 256, .size = 256};
    CmdCopyBuffer(cmd[1], buffer, buffer, 1, &copy);
    CHECK(EndCommandBuffer(cmd[1]) == VK_SUCCESS);
    VkFenceCreateInfo fc = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(CreateFence(device, &fc, NULL, &fence) == VK_SUCCESS);
    const unsigned sizes[] = {1, 8, COUNT};
    for (unsigned round = 0; round < sizeof sizes / sizeof sizes[0]; ++round) {
        unsigned n = sizes[round];
        VkSemaphore signals[COUNT], waits[COUNT];
        VkPipelineStageFlags stages[COUNT];
        VkExportSemaphoreCreateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkSemaphoreCreateInfo sc = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (unsigned i = 0; i < n; ++i) {
            sc.pNext = sync_files && i == 0 ? &export : NULL;
            CHECK(CreateSemaphore(device, &sc, NULL, &signals[i]) == VK_SUCCESS);
            waits[i] = signals[i];
            stages[i] = VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        memset(mapping, 0, 512);
        VkSubmitInfo producer = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
            .pCommandBuffers = &cmd[0], .signalSemaphoreCount = n, .pSignalSemaphores = signals};
        CHECK(QueueSubmit(queue, 1, &producer, VK_NULL_HANDLE) == VK_SUCCESS);
        if (sync_files) {
            LOAD(GetSemaphoreFdKHR); LOAD(ImportSemaphoreFdKHR);
            VkSemaphoreGetFdInfoKHR fd_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
                .semaphore = signals[0], .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
            int fd;
            CHECK(GetSemaphoreFdKHR(device, &fd_info, &fd) == VK_SUCCESS);
            sc.pNext = NULL;
            CHECK(CreateSemaphore(device, &sc, NULL, &waits[0]) == VK_SUCCESS);
            VkImportSemaphoreFdInfoKHR import = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                .semaphore = waits[0], .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = fd};
            CHECK(ImportSemaphoreFdKHR(device, &import) == VK_SUCCESS);
        }
        VkSubmitInfo consumer = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = n,
            .pWaitSemaphores = waits, .pWaitDstStageMask = stages, .commandBufferCount = 1, .pCommandBuffers = &cmd[1]};
        CHECK(QueueSubmit(queue, 1, &consumer, fence) == VK_SUCCESS);
        CHECK(WaitForFences(device, 1, &fence, VK_TRUE, 3000000000ull) == VK_SUCCESS);
        for (unsigned i = 64; i < 128; ++i) CHECK(((uint32_t *)mapping)[i] == 0x50495845);
        CHECK(ResetFences(device, 1, &fence) == VK_SUCCESS);
        if (sync_files) DestroySemaphore(device, waits[0], NULL);
        for (unsigned i = 0; i < n; ++i) DestroySemaphore(device, signals[i], NULL);
    }
    DestroyFence(device, fence, NULL);
    DestroyCommandPool(device, pool, NULL);
    UnmapMemory(device, memory);
    DestroyBuffer(device, buffer, NULL);
    FreeMemory(device, memory, NULL);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    int reference = !strcmp(argv[1], "--reference");
    char library[1024];
    if (reference) strcpy(library, "libvulkan.so.1");
    else {
        CHECK(snprintf(library, sizeof library, "%slibidroid_vulkan.so", argv[1]) < (int)sizeof library);
        CHECK(setenv("IDROID_VULKAN_DRIVER_DIR", argv[1], 1) == 0);
        CHECK(setenv("IDROID_VULKAN_HOOK_DIR", argv[1], 1) == 0);
        CHECK(setenv("TU_DEBUG", "noubwc,idroid840", 1) == 0);
    }
    void *shim = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    CHECK(shim);
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(shim, "vkGetInstanceProcAddr");
    CHECK(get);
    VkInstance instance = VK_NULL_HANDLE;
    LOAD(CreateInstance);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    CHECK(CreateInstance(&ci, NULL, &instance) == VK_SUCCESS);
    LOAD(EnumeratePhysicalDevices); LOAD(GetPhysicalDeviceProperties2); LOAD(CreateDevice);
    uint32_t count = 1;
    VkPhysicalDevice gpu;
    VkResult enumerated = EnumeratePhysicalDevices(instance, &count, &gpu);
    CHECK((enumerated == VK_SUCCESS || enumerated == VK_INCOMPLETE) && count == 1);
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    GetPhysicalDeviceProperties2(gpu, &props);
    CHECK(reference || (driver.driverID == VK_DRIVER_ID_MESA_TURNIP && strstr(props.properties.deviceName, "840")));
    LOAD(GetPhysicalDeviceExternalSemaphoreProperties);
    VkPhysicalDeviceExternalSemaphoreInfo external = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VkExternalSemaphoreProperties caps = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    GetPhysicalDeviceExternalSemaphoreProperties(gpu, &external, &caps);
    VkExternalSemaphoreFeatureFlags both = VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
    int sync_files = (caps.externalSemaphoreFeatures & both) == both;
    const char *fd_ext = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;

    float priority = 1;
    VkDeviceQueueCreateInfo qc = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceTimelineSemaphoreFeatures feature = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &feature,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc, .enabledExtensionCount = sync_files ? 1u : 0u,
        .ppEnabledExtensionNames = sync_files ? &fd_ext : NULL};
    CHECK(CreateDevice(gpu, &dc, NULL, &device) == VK_SUCCESS);
    LOAD(CreateSemaphore); LOAD(WaitSemaphores); LOAD(SignalSemaphore); LOAD(GetDeviceQueue); LOAD(QueueSubmit);
    LOAD(DeviceWaitIdle); LOAD(DestroySemaphore); LOAD(DestroyDevice); LOAD(DestroyInstance);
    wait_semaphores = WaitSemaphores;
    VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sc = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    uint64_t values[COUNT];
    for (unsigned i = 0; i < COUNT; ++i) {
        CHECK(CreateSemaphore(device, &sc, NULL, &sems[i]) == VK_SUCCESS);
        values[i] = 1;
    }
    VkSemaphoreWaitInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .flags = VK_SEMAPHORE_WAIT_ANY_BIT,
        .semaphoreCount = COUNT, .pSemaphores = sems, .pValues = values};
    CHECK(WaitSemaphores(device, &info, 0) == VK_TIMEOUT);
    CHECK(WaitSemaphores(device, &info, 1000000) == VK_TIMEOUT);
    struct watch a = {.info = info}, b = {.info = info};
    pthread_t wa, wb;
    CHECK(!pthread_create(&wa, NULL, watch, &a) && !pthread_create(&wb, NULL, watch, &b));
    usleep(15000);
    VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = sems[COUNT - 1], .value = 1};
    CHECK(SignalSemaphore(device, &signal) == VK_SUCCESS);
    CHECK(!pthread_join(wa, NULL) && !pthread_join(wb, NULL));
    CHECK(a.result == VK_SUCCESS && b.result == VK_SUCCESS);
    info.flags = 0;
    CHECK(WaitSemaphores(device, &info, 0) == VK_TIMEOUT);

    // Arm first. The GPU point does not exist yet and the other semaphore
    // stays unsignaled throughout. Only the submission can wake this wait.
    info.flags = VK_SEMAPHORE_WAIT_ANY_BIT;
    info.semaphoreCount = 2;
    a.info = info;
    CHECK(!pthread_create(&wa, NULL, watch, &a));
    usleep(10000);
    VkQueue queue;
    GetDeviceQueue(device, 0, 0, &queue);
    VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = values};
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &timeline,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &sems[1]};
    CHECK(QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    CHECK(!pthread_join(wa, NULL) && a.result == VK_SUCCESS);
    signal.semaphore = sems[0];
    CHECK(SignalSemaphore(device, &signal) == VK_SUCCESS);
    info.flags = 0;
    CHECK(WaitSemaphores(device, &info, 0) == VK_SUCCESS);
    CHECK(DeviceWaitIdle(device) == VK_SUCCESS);
    test_submit_dependencies(instance, get, gpu, queue, sync_files);
    LOAD(GetSemaphoreCounterValue);
    test_concurrent_waits(SignalSemaphore, GetSemaphoreCounterValue);
    for (unsigned i = 0; i < COUNT; ++i) DestroySemaphore(device, sems[i], NULL);
    DestroyDevice(device, NULL);
    DestroyInstance(instance, NULL);
    printf("%s: timeline waits and submission dependencies passed (sync-fd %s)\n",
        props.properties.deviceName, sync_files ? "tested" : "unavailable");
    return 0;
}
