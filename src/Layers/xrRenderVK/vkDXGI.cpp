// DXGI on Vulkan + SDL3: factory, adapters (Vulkan GPUs), outputs (SDL displays), swap chain.
// The swap chain's buffer 0 is an own texture that Present blits into the acquired swapchain image,
// which also converts between the engine's format and the surface's (e.g. RGBA -> BGRA).
#include "vkObjects.h"
#include "vkPresent.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>
#include <string>

#include <thread>

#include "vkFormat.h"
#include "../../Common/linux/dds_codec.h"

namespace
{
unsigned acquire_failures = 0; // consecutive acquires without an image
std::chrono::steady_clock::time_point acquire_failed_since;
long long ms_since(std::chrono::steady_clock::time_point t)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
}
} // namespace

namespace xrvk
{
    // Input-to-GPU-done latency: from the start of a frame on the CPU (the previous Present returned; the
    // engine reads input next) to the GPU finishing that frame's last submission. A thread waits on the
    // timeline for each frame in turn, so the measure has no frame-time granularity. Scanout comes on top
    // and does not depend on how far the CPU runs ahead, so it is left out.
    class LatencyWatch
    {
    public:
        using clock = std::chrono::steady_clock;
        LatencyWatch(VkDevice device, VkSemaphore timeline)
            : m_device(device), m_timeline(timeline), m_thread([this] { run(); })
        {
        }
        ~LatencyWatch()
        {
            {
                std::lock_guard<std::mutex> g(m_lock);
                m_stop = true;
            }
            m_cv.notify_one();
            m_thread.join();
        }
        void push(uint64_t value, clock::time_point start)
        {
            {
                std::lock_guard<std::mutex> g(m_lock);
                m_queue.emplace_back(value, start);
            }
            m_cv.notify_one();
        }
        // Average and 99th percentile (ms) of the frames finished since the last call; false if none.
        bool take(double &avg, double &p99)
        {
            std::vector<double> v;
            {
                std::lock_guard<std::mutex> g(m_lock);
                v.swap(m_samples);
            }
            if (v.empty())
                return false;
            std::sort(v.begin(), v.end());
            double sum = 0;
            for (double x : v)
                sum += x;
            avg = sum / v.size();
            p99 = v[size_t(v.size() * 0.99)];
            return true;
        }

    private:
        void run()
        {
            std::unique_lock<std::mutex> lk(m_lock);
            for (;;)
            {
                m_cv.wait(lk, [&] { return m_stop || !m_queue.empty(); });
                if (m_stop)
                    return;
                const auto [value, start] = m_queue.front();
                lk.unlock();
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                wi.semaphoreCount = 1;
                wi.pSemaphores = &m_timeline;
                wi.pValues = &value;
                VkResult r;
                do // bounded waits: the destructor must not wait for a GPU that never gets there
                    r = vkWaitSemaphores(m_device, &wi, 50'000'000);
                while (r == VK_TIMEOUT && !stop_requested());
                const auto done = clock::now();
                lk.lock();
                m_queue.pop_front();
                if (r == VK_SUCCESS)
                    m_samples.push_back(std::chrono::duration<double, std::milli>(done - start).count());
            }
        }
        bool stop_requested()
        {
            std::lock_guard<std::mutex> g(m_lock);
            return m_stop;
        }
        VkDevice m_device;
        VkSemaphore m_timeline;
        std::mutex m_lock;
        std::condition_variable m_cv;
        std::deque<std::pair<uint64_t, clock::time_point>> m_queue;
        std::vector<double> m_samples;
        bool m_stop = false;
        std::thread m_thread; // last: starts once the members above exist
    };
    namespace
    {
        std::unique_ptr<LatencyWatch> g_latency;
        LatencyWatch::clock::time_point g_frame_start = LatencyWatch::clock::now();
        uint64_t g_prev_frame_value = 0; // timeline value of the previous frame's last submission
    } // namespace

    bool Factory::has_interface(REFIID r) const
    {
        return iid_in(r, {__uuidof(IDXGIObject), __uuidof(IDXGIFactory), __uuidof(IDXGIFactory1), __uuidof(IDXGIFactory2),
                          __uuidof(IDXGIFactory3), __uuidof(IDXGIFactory4), __uuidof(IDXGIFactory5), __uuidof(IDXGIFactory6)});
    }
    bool Adapter::has_interface(REFIID r) const
    {
        return iid_in(r, {__uuidof(IDXGIObject), __uuidof(IDXGIAdapter), __uuidof(IDXGIAdapter1), __uuidof(IDXGIAdapter2),
                          __uuidof(IDXGIAdapter3), __uuidof(IDXGIAdapter4)});
    }
    bool Output::has_interface(REFIID r) const
    {
        return iid_in(r, {__uuidof(IDXGIObject), __uuidof(IDXGIOutput), __uuidof(IDXGIOutput1), __uuidof(IDXGIOutput2),
                          __uuidof(IDXGIOutput3), __uuidof(IDXGIOutput4), __uuidof(IDXGIOutput5), __uuidof(IDXGIOutput6)});
    }
    bool SwapChain::has_interface(REFIID r) const
    {
        return iid_in(r, {__uuidof(IDXGIObject), __uuidof(IDXGIDeviceSubObject), __uuidof(IDXGISwapChain), __uuidof(IDXGISwapChain1),
                          __uuidof(IDXGISwapChain2), __uuidof(IDXGISwapChain3), __uuidof(IDXGISwapChain4)});
    }

    // Frame generation shows two frames per engine frame, the second about half a frame later. Waiting for
    // that on the render thread would halve its frame rate, so a thread queues the presents at their times
    // (vkQueuePresentKHR under Core::queue_lock) and the render thread goes on. A frame is on screen when the
    // GPU finished it, not when it was submitted, so the thread first waits for the GPU, then holds a present
    // for its delay after the previous one. It holds at most kMaxJobs presents; their images stay acquired
    // until then (SwapChain::extra_images).
    struct PresentPacer
    {
        static constexpr size_t kMaxJobs = 2;
        struct Job
        {
            VkSwapchainKHR swapchain;
            uint32_t image;
            VkSemaphore wait;
            uint64_t gpu_value; // Core::timeline value of the submission that drew it
            double delay;       // seconds after the previous present
        };

        PresentPacer() : thread([this] { run(); }) {}
        ~PresentPacer()
        {
            {
                std::lock_guard<std::mutex> g(lock);
                stop = true;
            }
            changed.notify_all();
            thread.join(); // presents what is queued first
        }
        void push(const Job &job)
        {
            std::unique_lock<std::mutex> g(lock);
            changed.wait(g, [this] { return jobs.size() < kMaxJobs; });
            jobs.push_back(job);
            changed.notify_all();
        }
        // Waits until every queued present was made (before the swapchain is recreated or destroyed).
        void drain()
        {
            std::unique_lock<std::mutex> g(lock);
            changed.wait(g, [this] { return jobs.empty() && !busy; });
        }
        // The first failed vkQueuePresentKHR since the last call, else VK_SUCCESS.
        VkResult take_result()
        {
            return VkResult(result.exchange(VK_SUCCESS));
        }

    private:
        void run()
        {
            std::unique_lock<std::mutex> g(lock);
            for (;;)
            {
                changed.wait(g, [this] { return stop || !jobs.empty(); });
                if (jobs.empty())
                    return; // stop, nothing left
                const Job job = jobs.front();
                busy = true;
                g.unlock();
                Core &c = *core();
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                wi.semaphoreCount = 1;
                wi.pSemaphores = &c.timeline;
                wi.pValues = &job.gpu_value;
                vkWaitSemaphores(c.device, &wi, UINT64_MAX);
                if (job.delay > 0 && last.time_since_epoch().count())
                    std::this_thread::sleep_until(last + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                             std::chrono::duration<double>(job.delay)));
                VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                pi.waitSemaphoreCount = 1;
                pi.pWaitSemaphores = &job.wait;
                pi.swapchainCount = 1;
                pi.pSwapchains = &job.swapchain;
                pi.pImageIndices = &job.image;
                VkResult r;
                {
                    std::lock_guard<std::mutex> q(c.queue_lock);
                    r = vkQueuePresentKHR(c.queue, &pi);
                }
                if (r != VK_SUCCESS)
                {
                    int expected = VK_SUCCESS;
                    result.compare_exchange_strong(expected, int(r));
                }
                pacing_stats();
                g.lock();
                jobs.pop_front();
                busy = false;
                changed.notify_all();
            }
        }

        // Evenness of the presents: the intervals between them, logged every kStatPresents presents.
        void pacing_stats()
        {
            const auto now = std::chrono::steady_clock::now();
            if (last.time_since_epoch().count())
                intervals.push_back(std::chrono::duration<float, std::milli>(now - last).count());
            last = now;
            if (intervals.size() < kStatPresents)
                return;
            std::sort(intervals.begin(), intervals.end());
            float sum = 0;
            for (float i : intervals)
                sum += i;
            log("* vk pacing: %zu presents, interval mean %.2f ms, p10 %.2f, p50 %.2f, p90 %.2f, p99 %.2f", intervals.size(),
                sum / float(intervals.size()), intervals[intervals.size() / 10], intervals[intervals.size() / 2],
                intervals[intervals.size() * 9 / 10], intervals[intervals.size() * 99 / 100]);
            intervals.clear();
        }
        static constexpr size_t kStatPresents = 1200;
        std::chrono::steady_clock::time_point last{};
        std::vector<float> intervals;

        std::mutex lock;
        std::condition_variable changed;
        std::deque<Job> jobs;
        bool stop = false, busy = false;
        std::atomic<int> result{VK_SUCCESS};
        std::thread thread;
    };

    namespace
    {
        // DXGI adapter order: the preferred GPU first (adapter 0 is the one D3D11CreateDevice(nullptr) uses).
        std::vector<VkPhysicalDevice> adapter_order()
        {
            std::vector<VkPhysicalDevice> v = physical_devices();
            const VkPhysicalDevice best = preferred_physical_device();
            for (size_t i = 0; i < v.size(); ++i)
                if (v[i] == best)
                {
                    v.erase(v.begin() + i);
                    break;
                }
            v.insert(v.begin(), best);
            return v;
        }

        void to_wide(WCHAR *dst, size_t n, const char *src)
        {
            size_t i = 0;
            for (; src && src[i] && i + 1 < n; ++i)
                dst[i] = WCHAR(uint8_t(src[i]));
            dst[i] = 0;
        }

        VkPresentModeKHR pick_mode(VkPhysicalDevice phys, VkSurfaceKHR surface, UINT sync_interval)
        {
            if (sync_interval)
                return VK_PRESENT_MODE_FIFO_KHR; // always available
            uint32_t n = 0;
            vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &n, nullptr);
            std::vector<VkPresentModeKHR> modes(n);
            vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &n, modes.data());
            for (VkPresentModeKHR want : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR})
                for (VkPresentModeKHR m : modes)
                    if (m == want)
                        return m;
            return VK_PRESENT_MODE_FIFO_KHR;
        }

        void window_pixels(SDL_Window *w, uint32_t &width, uint32_t &height)
        {
            int x = 0, y = 0;
            SDL_GetWindowSizeInPixels(w, &x, &y);
            width = x > 0 ? uint32_t(x) : 1;
            height = y > 0 ? uint32_t(y) : 1;
        }
    } // namespace

    void SwapChain::create_swapchain(uint32_t width, uint32_t height)
    {
        Core &c = *core();
        if (pacer)
            pacer->drain(); // its presents name the old swapchain
        if (!surface)
            return;
        VkSurfaceCapabilitiesKHR caps;
        const VkResult cr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c.phys, surface, &caps);
        if (cr == VK_ERROR_SURFACE_LOST_KHR)
            return; // the next Present sees it too and recreates the surface
        XRVK_CHECK(cr);
        if (caps.currentExtent.width != UINT32_MAX)
            extent = caps.currentExtent;
        else
        {
            // The surface takes its size from the swapchain (Wayland): match the window, so a back
            // buffer smaller than the window (a lower vid_mode in full screen) is scaled by the present
            // pass (FSR) instead of the compositor.
            uint32_t pw = 0, ph = 0;
            window_pixels(window, pw, ph);
            extent = (pw > 1 && ph > 1) ? VkExtent2D{pw, ph} : VkExtent2D{width, height};
        }
        if (!extent.width || !extent.height)
            return; // minimised; recreated on the next Present/ResizeBuffers

        uint32_t nf = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(c.phys, surface, &nf, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(nf);
        vkGetPhysicalDeviceSurfaceFormatsKHR(c.phys, surface, &nf, formats.data());
        VkSurfaceFormatKHR chosen = formats.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : formats[0];
        for (const auto &f : formats) // UNORM: the engine writes already-encoded colour, like DXGI's R8G8B8A8_UNORM
            if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            {
                chosen = f;
                break;
            }
        swap_format = chosen.format;

        VkBool32 present_ok = VK_FALSE;
        XRVK_CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(c.phys, c.queue_family, surface, &present_ok));
        if (!present_ok)
            fail("the chosen GPU cannot present to this window");

        uint32_t count = desc.BufferCount > caps.minImageCount ? desc.BufferCount : caps.minImageCount + 1;
        count = std::max(count, caps.minImageCount + 1 + extra_images);
        if (caps.maxImageCount && count > caps.maxImageCount)
            count = caps.maxImageCount;
        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = surface;
        ci.minImageCount = count;
        ci.imageFormat = chosen.format;
        ci.imageColorSpace = chosen.colorSpace;
        ci.imageExtent = extent;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        ci.presentMode = mode;
        ci.clipped = VK_TRUE;
        ci.oldSwapchain = swapchain;
        VkSwapchainKHR next;
        {
            // Layers (MangoHud, the Steam overlay) submit and wait on our queue from inside these calls;
            // the queue must not be used by the present thread or a loader at the same time.
            std::lock_guard<std::mutex> q(c.queue_lock);
            XRVK_CHECK(vkCreateSwapchainKHR(c.device, &ci, nullptr, &next));
            if (swapchain)
                vkDestroySwapchainKHR(c.device, swapchain, nullptr);
        }
        swapchain = next;
        uint32_t n = 0;
        vkGetSwapchainImagesKHR(c.device, swapchain, &n, nullptr);
        images.resize(n);
        vkGetSwapchainImagesKHR(c.device, swapchain, &n, images.data());
        for (VkSemaphore s : present_ready)
            vkDestroySemaphore(c.device, s, nullptr);
        present_ready.assign(n, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (VkSemaphore &s : present_ready)
            XRVK_CHECK(vkCreateSemaphore(c.device, &si, nullptr, &s));
        for (VkSemaphore &s : acquired)
            if (!s)
                XRVK_CHECK(vkCreateSemaphore(c.device, &si, nullptr, &s));
        uint32_t win_w = 0, win_h = 0;
        window_pixels(window, win_w, win_h);
        log("* vk: swapchain %ux%u, %u images, present mode %d (window %ux%u px, surface extent %d x %d)", extent.width, extent.height, n,
            int(mode), win_w, win_h, int(caps.currentExtent.width), int(caps.currentExtent.height));
    }

    void SwapChain::destroy_swapchain()
    {
        Core &c = *core();
        if (pacer)
            pacer->drain();
        c.wait_idle();
        for (VkSemaphore s : present_ready)
            vkDestroySemaphore(c.device, s, nullptr);
        present_ready.clear();
        if (swapchain)
            vkDestroySwapchainKHR(c.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        images.clear();
    }

    bool SwapChain::recreate_surface()
    {
        Core &c = *core();
        destroy_swapchain();
        if (surface)
            SDL_Vulkan_DestroySurface(c.instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
        static bool reported = false; // a dead window system fails every frame: say it once
        if (!SDL_Vulkan_CreateSurface(window, c.instance, nullptr, &surface))
        {
            surface = VK_NULL_HANDLE;
            if (!reported)
                log("! vk: surface lost and not recreated (%s); frames are rendered but not shown", SDL_GetError());
            reported = true;
            return false;
        }
        reported = false;
        log("* vk: surface lost, recreated");
        mode = pick_mode(c.phys, surface, mode == VK_PRESENT_MODE_FIFO_KHR ? 1 : 0);
        create_swapchain(desc.Width, desc.Height);
        return swapchain != VK_NULL_HANDLE;
    }

    void SwapChain::create_back_buffer()
    {
        present_pass().reset_source();
        if (back_buffer)
            back_buffer->Release();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = desc.Width;
        d.Height = desc.Height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = desc.Format;
        d.SampleDesc = {1, 0};
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        back_buffer = create_texture2d(static_cast<Device *>(device), d, nullptr);
        if (!back_buffer)
            fail("cannot create the %ux%u back buffer (format %u)", d.Width, d.Height, unsigned(d.Format));
    }

    SwapChain::~SwapChain()
    {
        g_latency.reset(); // its thread waits on the device's timeline
        if (!core())
            return;
        destroy_swapchain();
        present_pass().destroy();
        Core &c = *core();
        for (VkSemaphore s : acquired)
            if (s)
                vkDestroySemaphore(c.device, s, nullptr);
        if (surface)
            SDL_Vulkan_DestroySurface(c.instance, surface, nullptr);
        if (back_buffer)
            back_buffer->Release();
        if (device)
            device->Release();
    }
} // namespace xrvk

namespace xrvk
{
    // XR_VK_SCREENSHOT=<file.png>: the back buffer of presented frame XR_VK_SCREENSHOT_FRAME (default 300)
    // is written as PNG (screenshot tests; works without looking at the window). With
    // XR_VK_SCREENSHOT_EVERY=<n> every n-th frame is written; "%d" in the path is the series number.
    // XR_VK_SCREENSHOT_FROM=<f> starts that series at the f-th present of the process, _COUNT=<k> stops it.
    struct Screenshot
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        void *ptr = nullptr;
        uint32_t w = 0, h = 0;
        bool swap_rb = false; // the source is BGRA

        // `image`: what goes to the screen (the back buffer, or the present pass output when active)
        void record(VkCommandBuffer cb, SwapChain *sc, VkImage image, uint32_t width, uint32_t height, bool bgra)
        {
            const char *path = getenv("XR_VK_SCREENSHOT");
            const char *at = getenv("XR_VK_SCREENSHOT_FRAME");
            const char *every = getenv("XR_VK_SCREENSHOT_EVERY");
            const uint64_t n = every ? uint64_t(atoll(every)) : 0;
            // XR_VK_SCREENSHOT_FROM / _COUNT bound a series (consecutive frames of one window: flicker checks)
            const char *from_s = getenv("XR_VK_SCREENSHOT_FROM");
            const char *count_s = getenv("XR_VK_SCREENSHOT_COUNT");
            static uint64_t total = 0; // all presents, across swapchains
            ++total;
            const uint64_t from = from_s ? uint64_t(atoll(from_s)) : 0;
            const uint64_t count = count_s ? uint64_t(atoll(count_s)) : ~0ull;
            const bool in_window = total >= from && (total - from) / (n ? n : 1) < count;
            const bool due = n ? (in_window && sc->presents && (from_s ? (total - from) % n == 0 : sc->presents % n == 0))
                               : sc->presents == uint64_t(at ? atoll(at) : 300);
            if (!path || !due)
                return;
            Core &c = *core();
            w = width;
            h = height;
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = VkDeviceSize(w) * h * 4;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo ai{};
            ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
            ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo info{};
            XRVK_CHECK(vmaCreateBuffer(c.vma, &bi, &ai, &buffer, &alloc, &info));
            ptr = info.pMappedData;
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {w, h, 1};
            vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &r);
            swap_rb = bgra;
        }

        void write(SwapChain *sc)
        {
            if (!buffer)
                return;
            Core &c = *core();
            c.wait_idle();
            std::vector<uint8_t> rgba(size_t(w) * h * 4);
            memcpy(rgba.data(), ptr, rgba.size());
            if (swap_rb)
                for (size_t i = 0; i < rgba.size(); i += 4)
                    std::swap(rgba[i], rgba[i + 2]);
            for (size_t i = 3; i < rgba.size(); i += 4)
                rgba[i] = 255; // the alpha of a back buffer is not shown
            const std::vector<uint8_t> png = xr_dds::write_png(rgba.data(), w, h);
            // "%d" in the path: the frame number (XR_VK_SCREENSHOT_EVERY writes a series)
            char path[1024];
            // numbered across swapchains (a level load creates a new one) so a series is never overwritten
            static int series = 0;
            snprintf(path, sizeof path, getenv("XR_VK_SCREENSHOT"), getenv("XR_VK_SCREENSHOT_EVERY") ? series++ : int(sc->presents));
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(png.data()), std::streamsize(png.size()));
            if (out.good())
            {
                log("* vk: screenshot of frame %llu written to %s", (unsigned long long)sc->presents, path);
            }
            else
                log("! vk: cannot write the screenshot %s", path);
            vmaDestroyBuffer(c.vma, buffer, alloc);
            buffer = VK_NULL_HANDLE;
        }
    };
} // namespace

#include "../../xrCore/xr_overlay_stats.h"
// defined in xrCore
extern __attribute__((visibility("default"))) xr_overlay_stats g_overlay_stats;
extern __attribute__((visibility("default"))) int g_overlay;

namespace xrvk
{
    // Frame statistics in the log every 600 presents: frame time (average, 99th percentile), and per
    // frame the backend's draw count, rendering scopes (each one a full barrier), program binds and the
    // CPU time spent preparing draws. The baseline of the performance track.
    // The overlay shows the last 30 frames; the GPU time is the counter's growth over those frames.
    static void update_overlay(const std::vector<double> &times)
    {
        static constexpr size_t kOverlayFrames = 30;
        static double gpu_at_start = 0;
        static size_t frames = 0;
        Core &c = *core();
        if (c.gpu_ms < gpu_at_start) // the log window reset the counters
            gpu_at_start = 0, frames = 0;
        if (++frames < kOverlayFrames || times.size() < kOverlayFrames)
            return;
        std::vector<double> last(times.end() - kOverlayFrames, times.end());
        double sum = 0;
        for (double v : last)
            sum += v;
        std::sort(last.begin(), last.end());
        g_overlay_stats.frame_ms = float(sum / kOverlayFrames);
        g_overlay_stats.p99_ms = float(last.back());
        g_overlay_stats.gpu_ms = float((c.gpu_ms - gpu_at_start) / double(frames));
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(c.vma, budgets);
        for (uint32_t h = 0; h < c.mem_props.memoryHeapCount; ++h)
            if (c.mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            {
                g_overlay_stats.vram_used_mb = uint32_t(budgets[h].statistics.blockBytes >> 20);
                g_overlay_stats.vram_budget_mb = uint32_t(budgets[h].budget >> 20);
                break;
            }
        gpu_at_start = c.gpu_ms;
        frames = 0;
    }

    // memory per Vulkan heap: what VMA allocated in it (usage) against what the driver offers (budget);
    // device-local heaps over budget spill resources into system memory
    int g_frames_to_memory_log = 0; // > 0: log the memory once that many frames are presented (after a resize)

    void log_memory(const char *when)
    {
        Core &c = *core();
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(c.vma, budgets);
        std::string heaps;
        for (uint32_t h = 0; h < c.mem_props.memoryHeapCount; ++h)
        {
            char one[96];
            snprintf(one, sizeof(one), "%s%s %llu/%llu MB", heaps.empty() ? "" : ", ",
                     (c.mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "VRAM" : "system",
                     (unsigned long long)(budgets[h].statistics.blockBytes >> 20), (unsigned long long)(budgets[h].budget >> 20));
            heaps += one;
        }
        auto mb = [&c](int k) { return (long long)(c.mem_bytes[k].load() >> 20); };
        auto n_ = [&c](int k) { return int(c.mem_count[k].load()); };
        log("* vk memory%s: %s (allocated/budget per heap) | textures %lld MB (%d), targets %lld MB (%d), staging textures %lld MB (%d), "
            "buffers %lld MB (%d), staging buffers %lld MB (%d)",
            when, heaps.c_str(), mb(Core::kMemTexture), n_(Core::kMemTexture), mb(Core::kMemTarget), n_(Core::kMemTarget),
            mb(Core::kMemStagingTexture), n_(Core::kMemStagingTexture), mb(Core::kMemBuffer), n_(Core::kMemBuffer),
            mb(Core::kMemStagingBuffer), n_(Core::kMemStagingBuffer));
        // only the kinds meant for VRAM: staging lives in system memory by design
        auto sys = [&c](int k) { return (long long)(c.mem_bytes_sysmem[k].load() >> 20); };
        if (sys(Core::kMemTexture) || sys(Core::kMemTarget) || sys(Core::kMemBuffer))
            log("! vk memory outside VRAM (VRAM full, the GPU reads it over PCIe): textures %lld MB, targets %lld MB, buffers %lld MB",
                sys(Core::kMemTexture), sys(Core::kMemTarget), sys(Core::kMemBuffer));
    }

    void frame_stats(SwapChain *, Context *ctx)
    {
        static constexpr uint32_t kStatFrames = 600;
        static std::vector<double> times;
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        times.push_back(std::chrono::duration<double, std::milli>(now - last).count());
        last = now;
        if (g_overlay)
            update_overlay(times);
        if (g_frames_to_memory_log > 0 && --g_frames_to_memory_log == 0)
            log_memory(" after resize");
        if (times.size() < kStatFrames)
            return;
        std::vector<double> sorted = times;
        std::sort(sorted.begin(), sorted.end());
        double sum = 0;
        for (double v : times)
            sum += v;
        const double avg = sum / times.size(), p99 = sorted[size_t(sorted.size() * 0.99)];
        const Context::Stats &s = ctx->stats;
        Core &c = *core();
        const double n = double(times.size());
        double lat = 0, lat99 = 0;
        if (g_latency)
            g_latency->take(lat, lat99);
        log("* vk stats: %.2f ms/frame (%.1f fps), p99 %.2f ms | per frame: GPU %.2f ms in %.1f submits, CPU waits for a frame slot %.2f ms, "
            "%.0f query polls not ready, %.0f draws, %.1f renderings, %.0f program binds, prepare %.2f ms | host heap %llu MB"
            " | latency %.2f ms, p99 %.2f ms (low_latency %d)",
            avg, 1000.0 / avg, p99, c.gpu_ms / n, c.submits / n, c.wait_ms / n, c.query_polls / n, s.draws / n, s.renderings / n,
            s.program_binds / n, s.prepare_ms / n, (unsigned long long)(c.heap->bytes_in_pages() >> 20), lat, lat99, c.low_latency);
        log_memory("");
        static const bool ab = getenv("XR_VK_AB") != nullptr;
        if (ab)
        {
            log("* vk ab: the window above ran variant %s", c.ab_b ? "B" : "A");
            c.ab_b = !c.ab_b;
            g_overlay_stats.ab_b = c.ab_b;
        }
        c.gpu_ms = c.wait_ms = 0;
        c.gpu_samples = c.submits = c.query_polls = 0;
        ctx->stats = {};
        times.clear();
    }
} // namespace xrvk

using namespace xrvk;

extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT, REFIID riid, void **factory)
{
    if (!factory)
        return E_POINTER;
    create_instance();
    auto *f = new Factory();
    const HRESULT hr = f->QueryInterface(riid, factory);
    f->Release();
    return hr;
}
extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void **factory)
{
    return CreateDXGIFactory2(0, riid, factory);
}
extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void **factory)
{
    return CreateDXGIFactory2(0, riid, factory);
}

HRESULT IDXGIFactory1::EnumAdapters1(UINT Adapter, IDXGIAdapter1 **ppAdapter)
{
    const auto order = adapter_order();
    if (!ppAdapter)
        return E_INVALIDARG;
    if (Adapter >= order.size())
        return DXGI_ERROR_NOT_FOUND;
    auto *a = new xrvk::Adapter();
    a->phys = order[Adapter];
    *ppAdapter = a;
    return S_OK;
}

HRESULT IDXGIFactory::EnumAdapters(UINT adapter_idx, IDXGIAdapter **adapter)
{
    IDXGIAdapter1 *a = nullptr;
    const HRESULT hr = static_cast<IDXGIFactory1 *>(this)->EnumAdapters1(adapter_idx, &a);
    *adapter = a;
    return hr;
}

HRESULT IDXGIFactory5::CheckFeatureSupport(DXGI_FEATURE feature, void *support_data, UINT support_data_size)
{
    if (feature == DXGI_FEATURE_PRESENT_ALLOW_TEARING && support_data && support_data_size == sizeof(BOOL))
    {
        *static_cast<BOOL *>(support_data) = FALSE; // tearing/VRR present path not implemented yet
        return S_OK;
    }
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT IDXGIFactory2::CreateSwapChainForHwnd(IUnknown *pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
                                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **ppSwapChain)
{
    if (ppSwapChain)
        *ppSwapChain = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    if (!pDevice || !hWnd || !pDesc || !ppSwapChain || !core())
        return E_INVALIDARG;
    auto *sc = new SwapChain();
    sc->window = static_cast<SDL_Window *>(hWnd); // HWND is the SDL_Window (Common/linux/win32_window)
    sc->desc = *pDesc;
    if (!sc->desc.Width || !sc->desc.Height)
        window_pixels(sc->window, sc->desc.Width, sc->desc.Height);
    ID3D11Device *dev = nullptr;
    if (FAILED(pDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void **>(&dev))))
    {
        sc->Release();
        return E_INVALIDARG;
    }
    sc->device = dev; // the swap chain keeps its device alive
    if (!SDL_Vulkan_CreateSurface(sc->window, core()->instance, nullptr, &sc->surface))
    {
        log("! vk: SDL_Vulkan_CreateSurface: %s", SDL_GetError());
        sc->Release();
        return E_FAIL;
    }
    sc->mode = pick_mode(core()->phys, sc->surface, 1);
    sc->create_swapchain(sc->desc.Width, sc->desc.Height);
    sc->create_back_buffer();
    *ppSwapChain = sc;
    return S_OK;
}

HRESULT IDXGIAdapter::GetDesc(DXGI_ADAPTER_DESC *desc)
{
    if (!desc)
        return E_INVALIDARG;
    auto *a = static_cast<xrvk::Adapter *>(static_cast<IDXGIAdapter4 *>(this));
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(a->phys, &p);
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(a->phys, &m);
    *desc = {};
    to_wide(desc->Description, 128, p.deviceName);
    desc->VendorId = p.vendorID;
    desc->DeviceId = p.deviceID;
    for (uint32_t h = 0; h < m.memoryHeapCount; ++h)
        if (m.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            desc->DedicatedVideoMemory += SIZE_T(m.memoryHeaps[h].size);
        else
            desc->SharedSystemMemory += SIZE_T(m.memoryHeaps[h].size);
    return S_OK;
}

HRESULT IDXGIAdapter1::GetDesc1(DXGI_ADAPTER_DESC1 *pDesc)
{
    if (!pDesc)
        return E_INVALIDARG;
    DXGI_ADAPTER_DESC d;
    static_cast<IDXGIAdapter *>(this)->GetDesc(&d);
    *pDesc = {};
    memcpy(pDesc->Description, d.Description, sizeof(d.Description));
    pDesc->VendorId = d.VendorId;
    pDesc->DeviceId = d.DeviceId;
    pDesc->DedicatedVideoMemory = d.DedicatedVideoMemory;
    pDesc->SharedSystemMemory = d.SharedSystemMemory;
    return S_OK;
}

// The application's usage and the driver's budget of the device-local heaps (LOCAL) or the others
// (NON_LOCAL), from VMA's heap budgets (VK_EXT_memory_budget when the driver has it).
HRESULT IDXGIAdapter3::QueryVideoMemoryInfo(UINT, DXGI_MEMORY_SEGMENT_GROUP segment_group, DXGI_QUERY_VIDEO_MEMORY_INFO *memory_info)
{
    if (!memory_info)
        return E_INVALIDARG;
    *memory_info = {};
    Core *c = core();
    if (!c || !c->vma)
        return DXGI_ERROR_INVALID_CALL;
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
    vmaGetHeapBudgets(c->vma, budgets);
    const bool local = segment_group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL;
    for (uint32_t h = 0; h < c->mem_props.memoryHeapCount; ++h)
        if (((c->mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) == local)
        {
            memory_info->Budget += budgets[h].budget;
            memory_info->CurrentUsage += budgets[h].usage;
        }
    memory_info->AvailableForReservation = memory_info->Budget / 2;
    return S_OK;
}

HRESULT IDXGIAdapter::EnumOutputs(UINT output_idx, IDXGIOutput **output)
{
    if (!output)
        return E_INVALIDARG;
    int n = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&n);
    if (!ids || output_idx >= UINT(n))
    {
        SDL_free(ids);
        return DXGI_ERROR_NOT_FOUND;
    }
    auto *o = new Output();
    o->display = ids[output_idx];
    SDL_free(ids);
    *output = o;
    return S_OK;
}

HRESULT IDXGIOutput::GetDesc(DXGI_OUTPUT_DESC *desc)
{
    if (!desc)
        return E_INVALIDARG;
    auto *o = static_cast<Output *>(static_cast<IDXGIOutput6 *>(this));
    *desc = {};
    to_wide(desc->DeviceName, 32, SDL_GetDisplayName(o->display));
    SDL_Rect r{};
    SDL_GetDisplayBounds(o->display, &r);
    desc->DesktopCoordinates = RECT{r.x, r.y, r.x + r.w, r.y + r.h};
    desc->AttachedToDesktop = TRUE;
    desc->Rotation = DXGI_MODE_ROTATION_IDENTITY;
    desc->Monitor = reinterpret_cast<HMONITOR>(uintptr_t(o->display)); // the encoding win32_window uses
    return S_OK;
}

HRESULT IDXGIOutput::GetDisplayModeList(DXGI_FORMAT format, UINT, UINT *mode_count, DXGI_MODE_DESC *desc)
{
    if (!mode_count)
        return E_INVALIDARG;
    auto *o = static_cast<Output *>(static_cast<IDXGIOutput6 *>(this));
    int n = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(o->display, &n);
    if (!modes)
        n = 0;
    if (!desc)
    {
        *mode_count = UINT(n);
        SDL_free(modes);
        return S_OK;
    }
    // DXGI lists modes smallest first; SDL largest first. The engine takes the first entry as the safe mode
    // when vid_mode is not in the list (CHW::selectResolution): with SDL's order an unknown 640x360 became
    // 5120x2880 on a display that offers it (4 fps). Same order as on Windows, also in the options menu.
    std::reverse(modes, modes + n);
    const UINT k = *mode_count < UINT(n) ? *mode_count : UINT(n);
    for (UINT i = 0; i < k; ++i)
    {
        const SDL_DisplayMode *m = modes[i];
        desc[i] = {};
        desc[i].Width = UINT(m->w * (m->pixel_density > 0 ? m->pixel_density : 1.f));
        desc[i].Height = UINT(m->h * (m->pixel_density > 0 ? m->pixel_density : 1.f));
        desc[i].RefreshRate.Numerator = m->refresh_rate_numerator ? UINT(m->refresh_rate_numerator) : UINT(m->refresh_rate + 0.5f);
        desc[i].RefreshRate.Denominator = m->refresh_rate_numerator ? UINT(m->refresh_rate_denominator) : 1;
        desc[i].Format = format;
    }
    SDL_free(modes);
    *mode_count = k;
    return k < UINT(n) ? DXGI_ERROR_MORE_DATA : S_OK;
}

HRESULT IDXGISwapChain::GetBuffer(UINT buffer_idx, REFIID riid, void **surface)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    if (buffer_idx != 0 || !surface)
        return E_INVALIDARG; // flip model: only buffer 0 is accessible
    return sc->back_buffer->QueryInterface(riid, surface);
}

HRESULT IDXGISwapChain::Present(UINT sync_interval, UINT flags)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    // DXGI_PRESENT_TEST only asks whether presenting would be visible (the engine does it every frame);
    // nothing is presented. A minimised window answers "occluded" like DXGI.
    if (flags & DXGI_PRESENT_TEST)
        return (SDL_GetWindowFlags(sc->window) & SDL_WINDOW_MINIMIZED) ? DXGI_STATUS_OCCLUDED : S_OK;
    Core &c = *core();
    auto lk = impl(static_cast<Device *>(sc->device)->immediate)->guard(); // the frame's commands are the context's
    impl(static_cast<Device *>(sc->device)->immediate)->capture_present(); // XR_VK_CAPTURE (vkCapture.cpp)
    // minimised or no surface: still execute the frame's work
    auto unshown = [&] {
        c.submit();
        c.next_frame();
        return S_OK;
    };
    // what the pacer's presents ran into since the last frame (handled like an own vkQueuePresentKHR below)
    if (sc->pacer)
    {
        const VkResult pr = sc->pacer->take_result();
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR)
        {
            c.wait_idle();
            sc->create_swapchain(sc->desc.Width, sc->desc.Height);
        }
        else if (pr == VK_ERROR_SURFACE_LOST_KHR)
            sc->recreate_surface();
        else if (pr != VK_SUCCESS)
            fail("vkQueuePresentKHR: %s (%d)%s", result_name(pr), int(pr), result_hint(pr));
    }
    const double delay = sc->present_delay;
    sc->present_delay = -1;
    if (delay >= 0 && !sc->pacer)
    {
        sc->pacer = std::make_unique<PresentPacer>();
        sc->extra_images = uint32_t(PresentPacer::kMaxJobs);
        c.wait_idle();
        sc->create_swapchain(sc->desc.Width, sc->desc.Height); // room for the held images
        log("* vk: present pacing on (frame generation)");
    }
    if (!sc->surface && !sc->recreate_surface())
        return unshown();
    const VkPresentModeKHR want = pick_mode(c.phys, sc->surface, sync_interval);
    if (want != sc->mode || !sc->swapchain)
    {
        sc->mode = want;
        c.wait_idle();
        sc->create_swapchain(sc->desc.Width, sc->desc.Height);
        if (!sc->swapchain)
            return unshown();
    }
    uint32_t idx = 0;
    VkSemaphore acquire = sc->acquired[c.frame];
    // XR_VK_TEST_ACQUIRE_NOT_READY=<present>[:<frames>]: from that present the acquire answers VK_NOT_READY (the
    // tester's NVIDIA state below) for that many frames (default 1), to test the recovery and its log
    static long fake_not_ready_at = -1, fake_not_ready_frames = 0;
    static const bool fake_parsed = [] {
        if (const char *e = getenv("XR_VK_TEST_ACQUIRE_NOT_READY"))
        {
            fake_not_ready_at = atol(e);
            const char *colon = strchr(e, ':');
            fake_not_ready_frames = colon ? std::max(1L, atol(colon + 1)) : 1L;
        }
        return true;
    }();
    (void)fake_parsed;
    static long fake_not_ready = 0;
    if (fake_not_ready_at >= 0 && long(sc->presents) >= fake_not_ready_at)
    {
        fake_not_ready = fake_not_ready_frames;
        fake_not_ready_at = -1;
    }
    VkResult r = fake_not_ready > 0 ? (--fake_not_ready, VK_NOT_READY) : vkAcquireNextImageKHR(c.device, sc->swapchain, UINT64_MAX, acquire, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR)
    {
        if (r == VK_ERROR_SURFACE_LOST_KHR)
        {
            if (!sc->recreate_surface())
                return unshown();
        }
        else
        {
            c.wait_idle();
            sc->create_swapchain(sc->desc.Width, sc->desc.Height);
        }
        if (!sc->swapchain)
            return unshown();
        r = vkAcquireNextImageKHR(c.device, sc->swapchain, UINT64_MAX, acquire, VK_NULL_HANDLE, &idx);
    }
    if (r == VK_ERROR_SURFACE_LOST_KHR)
    {
        sc->recreate_surface(); // shown again from the next frame, if a surface could be made
        return unshown();
    }
    if (r == VK_NOT_READY || r == VK_TIMEOUT)
    {
        // No image although the wait is unbounded: NVIDIA returned VK_NOT_READY with DLSS frame generation
        // (tester crash, v0.2.2) and then for every later acquire (tester, v0.2.4: frozen picture after
        // pausing). The acquire semaphore is not signalled, so this frame is dropped; a new swapchain
        // gives the images back, and the next frame acquires from it.
        // Consecutive failures, so a tester log shows whether an episode ended or the picture stayed frozen.
        if (++acquire_failures == 1)
            acquire_failed_since = std::chrono::steady_clock::now();
        const unsigned n = acquire_failures;
        if (n <= 5 || n == 10 || n == 100 || n == 1000 || n % 10000 == 0)
            log("! vk: vkAcquireNextImageKHR returned %s, frame not shown, swapchain recreated (%u in a row, %lld ms, "
                "after %llu presents, frame generation pacing %s)", result_name(r), n, (long long)ms_since(acquire_failed_since),
                (unsigned long long)sc->presents, sc->pacer ? "on" : "off");
        c.wait_idle();
        sc->create_swapchain(sc->desc.Width, sc->desc.Height);
        return unshown();
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        fail("vkAcquireNextImageKHR: %s (%d)%s", result_name(r), int(r), result_hint(r));
    if (acquire_failures)
    {
        log("* vk: acquire recovered after %u frames not shown, %lld ms", acquire_failures,
            (long long)ms_since(acquire_failed_since));
        acquire_failures = 0;
    }

    // end the engine's last rendering scope; the back buffer stays in GENERAL like every engine image
    VkCommandBuffer cb = impl(static_cast<Device *>(sc->device)->immediate)->outside_rendering();
    Texture2D *const source = sc->present_source ? sc->present_source : sc->back_buffer;
    sc->present_source = nullptr;
    transition(cb, &source->img, VK_IMAGE_LAYOUT_GENERAL);
    transfer_barrier(cb, true);
    // the swapchain image is only touched by the blit: the submit waits for the acquire at the transfer
    // stage (below), so the frame's other work, the present pass included, does not wait for the image
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = sc->images[idx];
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &dep);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    // gamma curve and upscaling, if active (vkPresent.cpp); otherwise the back buffer itself
    const PresentPass::Result shown = present_pass().record(cb, source->img, sc->extent);
    blit.srcOffsets[1] = {int32_t(shown.width), int32_t(shown.height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {int32_t(sc->extent.width), int32_t(sc->extent.height), 1};
    const bool same = shown.width == sc->extent.width && shown.height == sc->extent.height;
    const VkImage present_src = shown.image;
    const DXGI_FORMAT bf = sc->back_buffer->desc.Format;
    Screenshot shot;
    shot.record(cb, sc, present_src, shown.width, shown.height,
                present_src == source->img.image && (bf == DXGI_FORMAT_B8G8R8A8_UNORM || bf == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
    vkCmdBlitImage(cb, present_src, VK_IMAGE_LAYOUT_GENERAL, sc->images[idx],
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; // then the semaphore signal for the present
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier2(cb, &dep);

    c.submit(acquire, VK_PIPELINE_STAGE_2_TRANSFER_BIT, sc->present_ready[idx]);
    if (!g_latency)
        g_latency = std::make_unique<LatencyWatch>(c.device, c.timeline);
    g_latency->push(c.timeline_value, g_frame_start);
    if (sc->pacer)
    {
        sc->pacer->push({sc->swapchain, idx, sc->present_ready[idx], c.timeline_value, delay > 0 ? delay : 0});
        r = VK_SUCCESS; // its result is seen by the next Present
    }
    else
    {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &sc->present_ready[idx];
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc->swapchain;
        pi.pImageIndices = &idx;
        std::lock_guard<std::mutex> q(c.queue_lock);
        r = vkQueuePresentKHR(c.queue, &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
    {
        c.wait_idle();
        sc->create_swapchain(sc->desc.Width, sc->desc.Height);
    }
    else if (r == VK_ERROR_SURFACE_LOST_KHR)
        sc->recreate_surface(); // this frame is not shown
    else if (r != VK_SUCCESS)
        fail("vkQueuePresentKHR: %s (%d)%s", result_name(r), int(r), result_hint(r));
    shot.write(sc);
    frame_stats(sc, impl(static_cast<Device *>(sc->device)->immediate));
    ++sc->presents;
    c.next_frame();
    // r_low_latency: hold the next frame (and so its input) until the GPU caught up, instead of letting
    // the CPU queue up to kFramesInFlight frames that each add a GPU frame of delay
    const uint64_t this_frame = c.timeline_value;
    if (c.low_latency > 0)
    {
        const uint64_t until = c.low_latency >= 2 ? this_frame : g_prev_frame_value;
        if (until && c.completed_value() < until)
        {
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1;
            wi.pSemaphores = &c.timeline;
            wi.pValues = &until;
            const auto t0 = std::chrono::steady_clock::now();
            XRVK_CHECK(vkWaitSemaphores(c.device, &wi, UINT64_MAX));
            c.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
    }
    g_prev_frame_value = this_frame;
    g_frame_start = LatencyWatch::clock::now();
    return S_OK;
}

// Frame generation (xrRenderPC_R4/Dlss/FrameGenerationVK.cpp): the next Present shows texture instead of
// the back buffer. It must match the back buffer's size and stay alive until that Present has returned.
void xrvk_present_source(IDXGISwapChain *swap_chain, ID3D11Texture2D *texture)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(swap_chain));
    sc->present_source = texture ? static_cast<Texture2D *>(texture) : nullptr;
}

// Frame generation destroyed its output: a new image may get the same handle as a cached source view.
// Frame generation: the next Present is shown delay seconds after the previous one (0: once drawn).
// The first call starts present pacing for the swap chain's lifetime.
void xrvk_present_after(IDXGISwapChain *swap_chain, double delay)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(swap_chain));
    sc->present_delay = delay > 0 ? delay : 0;
}

void xrvk_present_forget_sources()
{
    present_pass().reset_source();
}

HRESULT IDXGISwapChain::ResizeBuffers(UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    if (buffer_count)
        sc->desc.BufferCount = buffer_count;
    if (format != DXGI_FORMAT_UNKNOWN)
        sc->desc.Format = format;
    sc->desc.Flags = flags;
    if (!width || !height)
        window_pixels(sc->window, width, height);
    sc->desc.Width = width;
    sc->desc.Height = height;
    core()->flush_and_wait();
    // The engine released its render targets just before (reset_begin) and creates them right after this
    // (reset_end); their memory is freed only once the GPU is done with them, so free it now: else the new
    // targets are allocated while the old ones still fill VRAM, and on a full card some land in system memory
    // (GPU time +30..150 % until the next restart, tester: "fps drops after changing an upscaler setting").
    core()->collect_completed(true);
    // a resolution change releases and recreates every render target: show where the memory went
    log_memory(" before resize");
    g_frames_to_memory_log = 60;
    sc->create_swapchain(width, height);
    sc->create_back_buffer();
    return S_OK;
}

HRESULT IDXGISwapChain::ResizeTarget(const DXGI_MODE_DESC *target_mode_desc)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    if (!target_mode_desc)
        return E_INVALIDARG;
    if (target_mode_desc->Width && target_mode_desc->Height)
        SDL_SetWindowSize(sc->window, int(target_mode_desc->Width), int(target_mode_desc->Height));
    return S_OK;
}

HRESULT IDXGISwapChain::SetFullscreenState(WINBOOL fullscreen, IDXGIOutput *output)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    // DXGI goes full screen on `output` (the engine passes the vid_monitor choice); SDL on the display the
    // window is on, so move the window there first
    const SDL_DisplayID target = (fullscreen && output) ? static_cast<Output *>(static_cast<IDXGIOutput6 *>(output))->display : 0;
    if (target && SDL_GetDisplayForWindow(sc->window) != target)
    {
        if (SDL_GetWindowFlags(sc->window) & SDL_WINDOW_FULLSCREEN)
            SDL_SetWindowFullscreen(sc->window, false);
        SDL_SetWindowPosition(sc->window, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target));
        SDL_SyncWindow(sc->window);
        if (SDL_GetDisplayForWindow(sc->window) != target)
            log("! vk: could not move the window to display %u for full screen (%s); it stays on display %u",
                unsigned(target), SDL_GetError(), unsigned(SDL_GetDisplayForWindow(sc->window)));
    }
    return SDL_SetWindowFullscreen(sc->window, fullscreen != FALSE) ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

HRESULT IDXGISwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC *desc)
{
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    if (!desc)
        return E_INVALIDARG;
    *desc = {};
    desc->BufferDesc.Width = sc->desc.Width;
    desc->BufferDesc.Height = sc->desc.Height;
    desc->BufferDesc.Format = sc->desc.Format;
    desc->SampleDesc = sc->desc.SampleDesc;
    desc->BufferUsage = sc->desc.BufferUsage;
    desc->BufferCount = sc->desc.BufferCount;
    desc->OutputWindow = static_cast<HWND>(sc->window);
    desc->Windowed = !(SDL_GetWindowFlags(sc->window) & SDL_WINDOW_FULLSCREEN);
    desc->SwapEffect = sc->desc.SwapEffect;
    desc->Flags = sc->desc.Flags;
    return S_OK;
}

HRESULT IDXGISwapChain1::GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc)
{
    if (!pDesc)
        return E_INVALIDARG;
    *pDesc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this))->desc;
    return S_OK;
}

HRESULT IDXGISwapChain3::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE colour_space, UINT *colour_space_support)
{
    if (!colour_space_support)
        return E_INVALIDARG;
    // only SDR sRGB output so far (HDR10 needs an HDR10 surface colour space; not implemented)
    *colour_space_support = colour_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
    return S_OK;
}

HRESULT IDXGISwapChain3::SetColorSpace1(DXGI_COLOR_SPACE_TYPE colour_space)
{
    return colour_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : E_INVALIDARG;
}

// ---- the rest of DXGI the engine and imgui touch -------------------------------------------------------

// Parents as in DXGI: device -> adapter -> factory; other objects have none here.
HRESULT IDXGIObject::GetParent(REFIID riid, void **parent)
{
    if (!parent)
        return E_INVALIDARG;
    *parent = nullptr;
    if (has_interface(__uuidof(IDXGIDevice))) // a device's parent: the adapter of its GPU
    {
        auto *a = new Adapter();
        a->phys = core() ? core()->phys : preferred_physical_device();
        const HRESULT hr = a->QueryInterface(riid, parent);
        a->Release();
        return hr;
    }
    if (!has_interface(__uuidof(IDXGIAdapter)))
        return E_NOINTERFACE;
    return CreateDXGIFactory2(0, riid, parent);
}

// The legacy swap-chain call (imgui's multi-viewport windows): same as CreateSwapChainForHwnd.
HRESULT IDXGIFactory::CreateSwapChain(IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **swapchain)
{
    if (swapchain)
        *swapchain = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    if (!desc || !swapchain)
        return E_INVALIDARG;
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = desc->BufferDesc.Width;
    d.Height = desc->BufferDesc.Height;
    d.Format = desc->BufferDesc.Format;
    d.SampleDesc = desc->SampleDesc;
    d.BufferUsage = desc->BufferUsage;
    d.BufferCount = desc->BufferCount;
    d.SwapEffect = desc->SwapEffect;
    d.Flags = desc->Flags;
    IDXGISwapChain1 *sc = nullptr;
    const HRESULT hr = static_cast<Factory *>(this)->CreateSwapChainForHwnd(device, desc->OutputWindow, &d, nullptr, nullptr, &sc);
    *swapchain = sc;
    return hr;
}

// The display the window is on.
HRESULT IDXGISwapChain::GetContainingOutput(IDXGIOutput **output)
{
    if (!output)
        return E_INVALIDARG;
    auto *sc = static_cast<SwapChain *>(static_cast<IDXGISwapChain4 *>(this));
    const SDL_DisplayID id = SDL_GetDisplayForWindow(sc->window);
    if (!id)
        return DXGI_ERROR_NOT_FOUND;
    auto *o = new Output();
    o->display = id;
    *output = o;
    return S_OK;
}

// Gamma control: DXGI applies the curve with the display's hardware ramp (exclusive full screen only).
// Here the engine's curve (CGammaControl: gamma, brightness, contrast, colour balance) is applied by a
// compute pass at Present (vkPresent.cpp), in windowed mode too.
HRESULT IDXGIOutput::GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *caps)
{
    if (!caps)
        return E_INVALIDARG;
    caps->ScaleAndOffsetSupported = FALSE;
    caps->MinConvertedValue = 0.f;
    caps->MaxConvertedValue = 1.f;
    caps->NumGammaControlPoints = PresentPass::kGammaPoints;
    for (uint32_t i = 0; i < PresentPass::kGammaPoints; ++i)
        caps->ControlPointPositions[i] = float(i) / float(PresentPass::kGammaPoints - 1);
    return S_OK;
}
HRESULT IDXGIOutput::SetGammaControl(const DXGI_GAMMA_CONTROL *control)
{
    if (!control)
        return E_INVALIDARG;
    float rgb[PresentPass::kGammaPoints][3];
    for (uint32_t i = 0; i < PresentPass::kGammaPoints; ++i)
    {
        rgb[i][0] = control->GammaCurve[i].Red;
        rgb[i][1] = control->GammaCurve[i].Green;
        rgb[i][2] = control->GammaCurve[i].Blue;
    }
    present_pass().set_gamma(rgb);
    return S_OK;
}
