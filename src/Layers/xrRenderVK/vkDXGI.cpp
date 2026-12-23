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
#include <limits>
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

    // Core versions before frame accounting have no frame IDs or Present outcome tracking.
    static uint64_t present_frame_id(const auto &c)
    {
        if constexpr (requires { c.frame_number(); })
            return c.frame_number();
        else
            return 0;
    }

    static void report_present(auto &c, uint64_t frame, VkResult result)
    {
        if constexpr (requires { c.frame_not_shown(frame); })
            if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
                c.frame_not_shown(frame);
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
            uint64_t frame;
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
                    // Report every failure here. take_result() retains only the first for recovery.
                    report_present(c, job.frame, r);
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
    // Sample at fixed boundaries even when the overlay is hidden. Both GPU counters reset with times.
    static void update_overlay(const std::vector<double> &times)
    {
        static constexpr size_t kOverlayFrames = 30;
        static double gpu_at_start = 0;
        static uint32_t samples_at_start = 0;
        if (times.size() % kOverlayFrames)
            return;
        Core &c = *core();
        const bool first = times.size() == kOverlayFrames;
        const double gpu_ms = c.gpu_ms - (first ? 0 : gpu_at_start);
        const uint32_t samples = c.gpu_samples - (first ? 0 : samples_at_start);
        gpu_at_start = c.gpu_ms;
        samples_at_start = c.gpu_samples;
        if (!g_overlay)
            return;
        std::vector<double> last(times.end() - kOverlayFrames, times.end());
        double sum = 0;
        for (double v : last)
            sum += v;
        std::sort(last.begin(), last.end());
        g_overlay_stats.frame_ms = float(sum / kOverlayFrames);
        g_overlay_stats.p99_ms = float(last.back());
        g_overlay_stats.gpu_ms = samples ? float(gpu_ms / samples) : std::numeric_limits<float>::quiet_NaN();
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(c.vma, budgets);
        for (uint32_t h = 0; h < c.mem_props.memoryHeapCount; ++h)
            if (c.mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            {
                g_overlay_stats.vram_used_mb = uint32_t(budgets[h].statistics.blockBytes >> 20);
                g_overlay_stats.vram_budget_mb = uint32_t(budgets[h].budget >> 20);
                break;
            }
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

    // Results arrive a few frames late. Keep the current counter deltas separate from the
    // completed recording window, whose variant is the one to use for A/B comparisons.
    static std::string end_stats_window(auto &c)
    {
        if constexpr (requires { c.end_stats_window(); })
            c.end_stats_window();

        if constexpr (requires { c.gpu_windows_done; })
        {
            static uint32_t logged = 0;
            if (c.gpu_windows_done && logged != c.gpu_windows_done)
            {
                logged = c.gpu_windows_done;
                const auto &w = c.gpu_window_done;
                char gpu[32] = "-", cpu[32] = "-";
                if (w.complete)
                    snprintf(gpu, sizeof(gpu), "%.2f", w.gpu_ms / w.complete);
                if (w.cpu_frames)
                    snprintf(cpu, sizeof(cpu), "%.2f", w.cpu_ms / w.cpu_frames);
                log("* vk gpu: window %u variant %s, %u frames, GPU %s ms, %u complete, %u incomplete, "
                    "%u untimed, %u unanswered, %u unshown, %u present_failed, peak %u submits, render CPU %s ms over %u frames",
                    w.window, w.ab_b ? "B" : "A", w.frames, gpu, w.complete, w.incomplete, w.untimed, w.unanswered,
                    w.unshown, w.present_failed, w.peak_submits, cpu, w.cpu_frames);
            }
        }
        if constexpr (requires { c.gpu_incomplete; })
        {
            static uint64_t previous = 0;
            const uint64_t incomplete = c.gpu_incomplete - previous;
            previous = c.gpu_incomplete;
            return std::to_string(incomplete);
        }
        else
            return "-"; // older Core versions do not track incomplete frames
    }

#if XR_OPT_STATS
    // The XR_OPT_STATS suffix of the "* vk stats" line, per frame over the same presents as the line. Checks:
    // full_barrier = rendering + dispatch + external; rendering = renderings; dispatch = 2 x dispatches
    // (+1 per dispatch whose descriptors failed); external = 2 x external records; recursive <= acquisitions.
    static std::string opt_stats(const Context::Stats &s, const ContextLock::Stats &l, double n)
    {
        const Context::Stats::Opt &o = s.opt;
        char acquire[32] = "-";
        if (l.sampled)
            snprintf(acquire, sizeof(acquire), "%.0f", l.sampled_ms * 1e6 / double(l.sampled));
        char buf[1024];
        snprintf(buf, sizeof(buf),
                 " | opt per frame over %.0f presents: full_barrier %.1f (rendering %.1f, dispatch %.1f, external %.1f), "
                 "dispatches %.1f, external records %.1f, clears outside rendering %.1f, pushes %.1f, set updates %.1f, "
                 "descriptor writes %.1f, set binds %.1f, bindings resolved %.1f, unchanged %.1f | guard acquisitions %.1f, "
                 "recursive %.1f, contended %.2f, contended wait %.3f ms, acquire %s ns (%llu samples)",
                 n, o.full_barriers / n, o.full_barrier_by[Context::Stats::kBarrierRendering] / n,
                 o.full_barrier_by[Context::Stats::kBarrierDispatch] / n, o.full_barrier_by[Context::Stats::kBarrierExternal] / n,
                 o.dispatch_calls / n, o.external_records / n, o.clears_outside / n, o.push_calls / n, o.set_updates / n,
                 o.descriptor_writes / n, o.set_binds / n, o.resolved / n, o.unchanged / n, l.acquisitions / n, l.recursive / n,
                 l.contended / n, l.contended_ms / n, acquire, (unsigned long long)l.sampled);
        return buf;
    }

    static_assert(Context::kPartDraws == Core::OptStats::kAutoCutDraws, "the automatic cut threshold moved");

    // The rest of the XR_OPT_STATS suffix: totals over the window's n presents (rare waits vanish in per-frame
    // averages). Checks:
    //   waits: flush_and_wait inclusive = its slot wait + queue idle + other (other >= 0); its slot wait is part of
    //     wait_ms; wait_ms + queue idle + device idle never overlap on one thread (device idle may run on others).
    //   submits = flush (automatic cuts among them) + flush_and_wait + present/other (Present, unshown frames).
    //   gpu: slots = complete + truncated (more than Frame::kTimedParts parts, never averaged) + unanswered; slots =
    //     presents + flush_and_wait submits (+ unshown frames). GPU ms on the line = complete slots only.
    //   lua gc: engine frames finished by the main thread since the last line (unpresented ones included).
    //   slowest: the six longest present intervals of the window; pooled over ten windows they hold the six longest
    //     of 6000 presents, i.e. the 0.1% tail.
    static std::string core_opt_stats(Core &c, const std::vector<double> &sorted, double n)
    {
        Core::OptStats &o = c.opt;
        static uint64_t incomplete_at_start = 0;
        const uint64_t truncated = c.gpu_incomplete - incomplete_at_start;
        incomplete_at_start = c.gpu_incomplete;
        const uint64_t idle_calls = o.idle_calls.exchange(0, std::memory_order_relaxed);
        const double idle_ms = double(o.idle_ns.exchange(0, std::memory_order_relaxed)) * 1e-6;
        const double other_ms = o.fw_ms - o.fw_slot_ms - o.fw_idle_ms;
        const uint64_t present_other = c.submits - std::min<uint64_t>(c.submits, o.flushes + o.fw_submits);
        char coverage[32] = "-";
        if (o.slots)
            snprintf(coverage, sizeof(coverage), "%.1f%%", 100.0 * c.gpu_samples / double(o.slots));
        char gc[256] = "-";
        const xr_lua_gc_stats::totals g = g_overlay_stats.lua_gc.take_completed();
        if (g.frames)
        {
            const double gc_ms = double(g.elapsed_ns) * 1e-6;
            snprintf(gc, sizeof(gc), "%llu steps, %llu cycles, %.3f ms (%.4f ms/engine frame, %.4f ms/present), max step %.3f ms",
                     (unsigned long long)g.steps, (unsigned long long)g.cycles, gc_ms, gc_ms / double(g.frames), gc_ms / n,
                     double(g.max_step_ns) * 1e-6);
        }
        std::string slowest;
        for (size_t i = 0; i < 6 && i < sorted.size(); ++i)
        {
            char one[16];
            snprintf(one, sizeof(one), "%s%.2f", i ? "," : "", sorted[sorted.size() - 1 - i]);
            slowest += one;
        }
        char buf[1536];
        snprintf(buf, sizeof(buf),
                 " | waits over %.0f presents: wait_ms %.2f ms, flush_and_wait %llu calls %.2f ms inclusive = slot wait %.2f ms "
                 "(in wait_ms) + queue idle %.2f ms + other %.2f ms, device idle %llu calls %.2f ms, non-overlapping %.2f ms"
                 " | submits %u = flush %llu (automatic cuts %llu) + flush_and_wait %llu + present/other %llu, peak %u parts/slot"
                 " | gpu slots %llu: complete %u (coverage %s), truncated %llu (%llu untimed parts past %u), unanswered %llu"
                 " | lua gc over %llu engine frames: %s | slowest 6 intervals ms: %s",
                 n, c.wait_ms, (unsigned long long)o.fw_calls, o.fw_ms, o.fw_slot_ms, o.fw_idle_ms, other_ms,
                 (unsigned long long)idle_calls, idle_ms, c.wait_ms + o.fw_idle_ms + idle_ms, c.submits,
                 (unsigned long long)o.flushes, (unsigned long long)o.flush_cuts, (unsigned long long)o.fw_submits,
                 (unsigned long long)present_other, o.peak_parts, (unsigned long long)o.slots, c.gpu_samples, coverage,
                 (unsigned long long)truncated, (unsigned long long)o.untimed_parts, Frame::kTimedParts,
                 (unsigned long long)o.unanswered, (unsigned long long)g.frames, gc, slowest.c_str());
        o.reset();
        return buf;
    }
#endif

    // vkContext.cpp: logs and resets the r__vk_color_clear_sync counts of the window (XR_VK_AB only)
    void color_clear_window_end(bool variant_b);
    // vkContext.cpp: logs and resets the r__vk_part_draws automatic cut counts of the window (XR_VK_AB only)
    void part_draws_window_end(bool variant_b);
    // vkContext.cpp: logs the XR_VK_SCOPE_SYNC counts of the window (env set only); reset with Context::stats
    void scope_sync_window_end(const Context::Stats &s);

    // Under the immediate context guard. Consume arrivals before a stats reset
    // and after next_frame, including unshown slots. Low-latency is a different
    // wait even though the legacy counter adds both. These are receipt times,
    // not GPU timings of the engine frame currently being measured.
    static void cpu_receipts(Core &c, bool reset = false, bool latency_only = false)
    {
        static double wait = 0, gpu = 0;
        static uint32_t samples = 0;
        auto &v = xr_cpu::vk;
        if (v.active && c.wait_ms >= wait && c.gpu_samples >= samples)
        {
            if (!latency_only)
                v.slot_ms += c.wait_ms - wait;
            v.gpu_ms += c.gpu_ms - gpu;
            v.gpu_samples += c.gpu_samples - samples;
            v.window_end |= reset;
        }
#if XR_OPT_STATS
        static double queue_idle = 0;
        static uint64_t idle_ns = 0;
        const auto idle = c.opt.idle_ns.load(std::memory_order_relaxed);
        if (v.active)
        {
            v.idle_available = true;
            if (c.opt.fw_idle_ms >= queue_idle)
                v.queue_idle_ms += c.opt.fw_idle_ms - queue_idle;
            if (idle >= idle_ns)
                v.device_idle_ms += double(idle - idle_ns) * 1e-6;
        }
        queue_idle = reset ? 0 : c.opt.fw_idle_ms;
        idle_ns = reset ? 0 : idle;
#endif
        wait = reset ? 0 : c.wait_ms;
        gpu = reset ? 0 : c.gpu_ms;
        samples = reset ? 0 : c.gpu_samples;
    }

    // XR_LIGHT_SMAP_CACHE=1 (lights_render.cpp, light_smap_cache): work that trades GPU time for CPU time runs only
    // while the GPU has room. Decided every kGateFrames presents from the window's present intervals, its GPU time
    // (timed slots, scaled to all slots) and the CPU's waits for a frame slot (wait_ms: next_frame, r_low_latency):
    //   room:    GPU busy under 80% of the interval and the CPU waited under 10% of it, two windows in a row: on
    //            (more after a recent switch off, see the back-off in present());
    //   limited: GPU busy over 90%, the CPU waited over 20%, or under a quarter of the slots timed: off at once.
    // Between the bands the state stays: the cached path itself moves GPU and CPU time by a few percent of the frame.
    // r_low_latency makes the CPU wait for the GPU on purpose every frame: then only the GPU share decides. A frame
    // capped by vsync also makes the CPU wait for a slot: off there, where saved CPU time would show nowhere.
    // Written by Present (frame_stats), read by the render thread: relaxed, one frame late at worst.
    static std::atomic<bool> g_gpu_headroom{false};

    // lights_render.cpp declares it itself (vkExternal.h stays as it is)
    bool gpu_headroom();
    bool gpu_headroom()
    {
        return g_gpu_headroom.load(std::memory_order_relaxed);
    }

    // The opposite question, for work that trades CPU time for GPU time (r__near_first): the GPU is what the frame waits
    // for, or soon will. Its own band, on over 80% busy and off under 70%. The bar sits at 82-88%: there the sorting takes
    // 0.3-1.3 ms off the gbuffer pass and the frame time stays the same (six runs), so the band reaches below it.
    static std::atomic<bool> g_gpu_limited{false};
    bool gpu_limited(); // r__dsgraph_build.cpp declares it itself
    bool gpu_limited()
    {
        return g_gpu_limited.load(std::memory_order_relaxed);
    }

    // lights_render.cpp declares it itself (T-0098): the largest device-local heap stays at or under `share` of the
    // driver's budget with `bytes` more allocated. VMA's usage includes allocations whose deferred free is still pending
    // (released images wait for their last submission). Without VK_EXT_memory_budget VMA estimates the budget (80% of
    // the heap) and counts its own allocations only. Any thread (vmaGetHeapBudgets is thread-safe).
    bool vram_room(uint64_t bytes, double share);
    bool vram_room(uint64_t bytes, double share)
    {
        Core &c = *core();
        if (!c.vma)
            return false;
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(c.vma, budgets);
        uint32_t vram = UINT32_MAX;
        for (uint32_t h = 0; h < c.mem_props.memoryHeapCount; ++h)
            if ((c.mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
                (vram == UINT32_MAX || c.mem_props.memoryHeaps[h].size > c.mem_props.memoryHeaps[vram].size))
                vram = h;
        if (vram == UINT32_MAX)
            return false;
        const VmaBudget &b = budgets[vram];
        return b.budget && double(b.usage + bytes) <= double(b.budget) * share;
    }

    // r4_texture_streamer.cpp declares it itself: bytes of the largest device-local heap that VMA has allocated from the
    // driver but nothing uses right now (freed textures leave such holes). New textures go there first.
    uint64_t vram_slack();
    uint64_t vram_slack()
    {
        Core &c = *core();
        if (!c.vma)
            return 0;
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(c.vma, budgets);
        uint32_t vram = UINT32_MAX;
        for (uint32_t h = 0; h < c.mem_props.memoryHeapCount; ++h)
            if ((c.mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
                (vram == UINT32_MAX || c.mem_props.memoryHeaps[h].size > c.mem_props.memoryHeaps[vram].size))
                vram = h;
        if (vram == UINT32_MAX)
            return 0;
        const VmaStatistics &s = budgets[vram].statistics;
        return s.blockBytes > s.allocationBytes ? s.blockBytes - s.allocationBytes : 0;
    }

    static std::atomic<bool> scope_targets{false};
    void scope_targets_made(bool made); // r4_R_render.cpp: the scope view's own targets are there
    void scope_targets_made(bool made) { scope_targets = made; }

    // Video memory that textures may fill, render targets and buffers counted in. One rule for the placement of new
    // textures (vkTexture.cpp) and for the streamer's budget: with two, the streamer believed in room that the placement
    // did not give, and what it brought in landed in system memory. What is kept free: the targets the scope view makes
    // on the first aim (two thirds of the others) and a margin for what the driver's budget does not see.
    uint64_t vram_texture_ceiling(uint64_t budget);
    uint64_t vram_texture_ceiling(uint64_t budget)
    {
        const uint64_t targets = uint64_t(std::max<int64_t>(core()->mem_bytes[Core::kMemTarget].load(), 0));
        const uint64_t reserve = (scope_targets ? uint64_t(64) << 20 : std::max<uint64_t>(uint64_t(192) << 20, targets * 2 / 3)) +
                                 (uint64_t(128) << 20);
        return budget > reserve ? budget - reserve : 0;
    }

    // the memory of this texture is not on the card: every read of it goes over PCIe
    bool outside_vram(ID3D11Resource *r);
    bool outside_vram(ID3D11Resource *r)
    {
        const Image *img = r ? image_of(r) : nullptr;
        if (!img || !img->alloc || img->usage == D3D11_USAGE_STAGING)
            return false;
        VkMemoryPropertyFlags props = 0;
        vmaGetAllocationMemoryProperties(core()->vma, img->alloc, &props);
        return !(props & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }

    namespace headroom_gate
    {
        static constexpr uint32_t kGateFrames = 30;
        static double base_wait = 0, base_gpu = 0, interval = 0;
        static int64_t base_samples = 0;
        static uint64_t base_incomplete = 0;
        static uint32_t presents = 0, room_windows = 0;
        static bool primed = false;

        static void rebase(const Core &c)
        {
            base_wait = c.wait_ms;
            base_gpu = c.gpu_ms;
            base_samples = int64_t(c.gpu_samples);
            base_incomplete = c.gpu_incomplete;
            interval = 0;
            presents = 0;
        }

        // every present, before frame_stats may reset the counters (the interval is the one that just ended)
        static void present(const Core &c, double interval_ms)
        {
            if (!primed)
            {
                primed = true;
                rebase(c);
                return;
            }
            interval += interval_ms;
            if (++presents < kGateFrames)
                return;
            const double n = double(presents), frame = interval / n;
            const int64_t samples = int64_t(c.gpu_samples) - base_samples; // complete slots
            const double slots = double(samples) + double(c.gpu_incomplete - base_incomplete); // + truncated ones
            const bool timed = samples > 0 && double(samples) * 4.0 >= slots;
            const double gpu = timed ? (c.gpu_ms - base_gpu) / double(samples) * slots / n : 0; // per present
            const double busy = frame > 0 ? gpu / frame : 1.0;
            if (!timed || busy < 0.70)
                g_gpu_limited.store(false, std::memory_order_relaxed);
            else if (busy > 0.80)
                g_gpu_limited.store(true, std::memory_order_relaxed);
            const double waited = c.low_latency > 0 || frame <= 0 ? 0 : (c.wait_ms - base_wait) / n / frame;
            const bool limited = !timed || busy > 0.90 || waited > 0.20;
            const bool room = !limited && busy < 0.80 && waited < 0.10;
            room_windows = room ? room_windows + 1 : 0;
            // T-0098 back-off: a switch off soon after a switch on (under kStableOn windows) doubles the room windows
            // the next switch on needs (2, 4, ... kMaxNeed: up to 16 s at 30 fps); staying on that long resets it
            static constexpr uint32_t kStableOn = 20, kMaxNeed = 16;
            static uint32_t on_need = 2, on_windows = 0;
            const bool on = g_gpu_headroom.load(std::memory_order_relaxed);
            if (limited)
            {
                if (on)
                    on_need = on_windows >= kStableOn ? 2 : std::min(on_need * 2, kMaxNeed);
                on_windows = 0;
                g_gpu_headroom.store(false, std::memory_order_relaxed);
            }
            else if (on)
                ++on_windows;
            else if (room_windows >= on_need)
            {
                on_windows = 0;
                g_gpu_headroom.store(true, std::memory_order_relaxed);
            }
            rebase(c);
        }

        // frame_stats zeroes wait_ms, gpu_ms and gpu_samples every kStatFrames: the open window keeps its deltas
        static void before_reset(const Core &c)
        {
            base_wait -= c.wait_ms;
            base_gpu -= c.gpu_ms;
            base_samples -= int64_t(c.gpu_samples);
        }
    } // namespace headroom_gate

    void frame_stats(SwapChain *, Context *ctx)
    {
        static constexpr uint32_t kStatFrames = 600;
        static std::vector<double> times;
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        times.push_back(std::chrono::duration<double, std::milli>(now - last).count());
        last = now;
        headroom_gate::present(*core(), times.back());
        // A long frame is a hitch the 600-frame average hides (first-use texture uploads and links after a load):
        // log each one with its present number, so its place among the load messages shows its cause
        static uint64_t presents = 0;
        static int long_logged = 0;
        ++presents;
        if (times.back() > 50.0 && long_logged < 300)
        {
            ++long_logged;
            log("* vk: long frame %llu: %.1f ms", (unsigned long long)presents, times.back());
        }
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
        cpu_receipts(c, true); // before core_opt_stats resets the idle counters
        auto incomplete = end_stats_window(c);
#if XR_OPT_STATS
        incomplete += opt_stats(s, ctx->lock.stats, n); // the line's last field: the suffix follows it
        incomplete += core_opt_stats(c, sorted, n);     // before wait_ms and the GPU counters are reset below
#endif
        char gpu[32] = "-";
        if (c.gpu_samples)
            snprintf(gpu, sizeof(gpu), "%.2f", c.gpu_ms / c.gpu_samples);
        log("* vk stats: %.2f ms/frame (%.1f fps), p99 %.2f ms | per frame: GPU %s ms in %.1f submits, CPU waits for a frame slot %.2f ms, "
            "%.0f query polls not ready, %.0f draws, %.1f renderings, %.0f program binds, prepare %.2f ms | host heap %llu MB"
            " | latency %.2f ms, p99 %.2f ms (low_latency %d) | results received: gpu_samples %u, gpu_incomplete %s",
            avg, 1000.0 / avg, p99, gpu, c.submits / n, c.wait_ms / n, c.query_polls / n, s.draws / n, s.renderings / n,
            s.program_binds / n, s.prepare_ms / n, (unsigned long long)(c.heap->bytes_in_pages() >> 20), lat, lat99, c.low_latency,
            c.gpu_samples, incomplete.c_str());
        log_memory("");
        color_clear_window_end(c.ab_b); // the variant of the window that just ended, before the flip below
        part_draws_window_end(c.ab_b);
        scope_sync_window_end(s);
        static const bool ab = getenv("XR_VK_AB") != nullptr;
        if (ab)
        {
            log("* vk ab: the window above ran variant %s", c.ab_b ? "B" : "A");
            c.ab_b = !c.ab_b;
            g_overlay_stats.ab_b = c.ab_b;
        }
        headroom_gate::before_reset(c);
        c.gpu_ms = c.wait_ms = 0;
        c.gpu_samples = c.submits = c.query_polls = 0;
        ctx->stats = {};
#if XR_OPT_STATS
        ctx->lock.stats = {}; // Present holds the lock: no acquisition is counted concurrently
#endif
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

// The application's usage and the driver's budget of video memory (LOCAL) or of the heaps that are not device-local
// (NON_LOCAL), from VMA's heap budgets (VK_EXT_memory_budget when the driver has it). LOCAL is the largest
// device-local heap only: that is where textures and targets live. A second small device-local heap (the 256 MB
// host-visible BAR window without resizable BAR) cannot take them, and counting it made a full VRAM look 240 MB
// emptier, so texture promotion and streaming kept filling it until textures spilled to system memory.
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
    const auto device_local = [c](uint32_t h) { return (c->mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0; };
    if (segment_group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL)
    {
        uint32_t vram = VK_MAX_MEMORY_HEAPS;
        for (uint32_t h = 0; h < c->mem_props.memoryHeapCount; ++h)
            if (device_local(h) && (vram == VK_MAX_MEMORY_HEAPS || c->mem_props.memoryHeaps[h].size > c->mem_props.memoryHeaps[vram].size))
                vram = h;
        if (vram != VK_MAX_MEMORY_HEAPS)
        {
            memory_info->Budget = budgets[vram].budget;
            memory_info->CurrentUsage = budgets[vram].usage;
        }
    }
    else
        for (uint32_t h = 0; h < c->mem_props.memoryHeapCount; ++h)
            if (!device_local(h))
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
        cpu_receipts(c);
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
    auto acquire_image = [&] {
        XR_CPU_SCOPE(acquire);
        return vkAcquireNextImageKHR(c.device, sc->swapchain, UINT64_MAX, acquire, VK_NULL_HANDLE, &idx);
    };
    VkResult r = fake_not_ready > 0 ? (--fake_not_ready, VK_NOT_READY) : acquire_image();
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
        r = acquire_image();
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
        XR_CPU_SCOPE(present);
        sc->pacer->push({sc->swapchain, idx, sc->present_ready[idx], c.timeline_value, present_frame_id(c), delay > 0 ? delay : 0});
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
        {
            XR_CPU_SCOPE(present);
            std::lock_guard<std::mutex> q(c.queue_lock);
            r = vkQueuePresentKHR(c.queue, &pi);
        }
        report_present(c, present_frame_id(c), r);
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
    if (xr_cpu::vk.active && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR))
    {
        if (sc->pacer)
            ++xr_cpu::vk.queued; // asynchronous result not yet known
        else
            ++xr_cpu::vk.shown;
    }
    shot.write(sc);
    frame_stats(sc, impl(static_cast<Device *>(sc->device)->immediate));
    ++sc->presents;
    c.next_frame();
    cpu_receipts(c);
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
            XR_CPU_SCOPE(latency);
            XRVK_CHECK(vkWaitSemaphores(c.device, &wi, UINT64_MAX));
            const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            c.wait_ms += waited;
            cpu_receipts(c, false, true);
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
