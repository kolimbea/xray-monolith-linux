// ID3D11Device::Create*Shader and the programs built from them (see vkObjects.h, vkShader.h).
#include "vkObjects.h"

#include <spirv_reflect.h>

#include <algorithm>
#include <array>
#include <unistd.h>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <pthread.h>
#include <sys/resource.h>

namespace xrvk
{
    // Entries (and the modules they hold) live as long as the device: X-Ray creates its shaders once at
    // load time, so the set of programs stays bounded by the shader combinations the game uses.
    struct ProgramCache
    {
        std::mutex lock;
        std::map<std::array<uint64_t, size_t(Stage::Count)>, std::unique_ptr<Program>> programs;

        // Prelink (see prelink below). The live modules by content hash, so a combination recorded by an
        // earlier run (module ids are per-run counters) can be found again. Lock order: lock, modules_lock.
        struct Registered
        {
            uint64_t id;
            std::weak_ptr<const ShaderModule> module;
        };
        std::mutex modules_lock;
        std::unordered_map<uint64_t, Registered> by_hash; // the newest module of each content
        std::unordered_map<uint64_t, uint64_t> hash_of;   // module id -> content hash, for every live module

        std::mutex worker_lock; // never held while taking another lock
        std::condition_variable wake;
        uint64_t registered = 0;   // modules registered so far: a change asks for a scan
        bool list_changed = false; // a new combination was recorded: the list file wants a write
        std::atomic<bool> stop{false};
        std::thread worker;
    };

    Device::Device() : programs(std::make_unique<ProgramCache>())
    {
    }

    Device::~Device()
    {
        // the worker links into this device's cache: it stops (after its current link) before the cache dies
        if (programs->worker.joinable())
        {
            {
                std::lock_guard<std::mutex> g(programs->worker_lock);
                programs->stop = true;
            }
            programs->wake.notify_all();
            programs->worker.join();
        }
        if (dxgi)
            dxgi->Release();
        if (Core *c = core(); c && !programs->programs.empty())
            c->wait_idle(); // programs may still be referenced by recorded work
    }

    Program::~Program()
    {
        Core *c = core();
        if (!c)
            return;
        for (VkShaderEXT s : shaders)
            if (s)
                c->ext.destroy_shader(c->device, s, nullptr);
        if (layout)
            vkDestroyPipelineLayout(c->device, layout, nullptr);
        if (set_layout)
            vkDestroyDescriptorSetLayout(c->device, set_layout, nullptr);
    }

    namespace
    {
        const char *stage_name(Stage s)
        {
            static const char *const n[] = {"vertex", "hull", "domain", "geometry", "pixel", "compute"};
            return n[size_t(s)];
        }

        // Inter-stage variables of one side of a stage interface: where the location word is, the canonical
        // location D3DCompile gave the semantic, and how many locations the variable takes.
        struct IoVar
        {
            size_t word;
            uint32_t location, slots;
        };

        bool io_vars(const std::vector<uint32_t> &code, bool input, bool per_vertex, std::vector<IoVar> &out)
        {
            SpvReflectShaderModule m{};
            if (spvReflectCreateShaderModule2(SPV_REFLECT_MODULE_FLAG_NO_COPY, code.size() * 4, code.data(), &m) != SPV_REFLECT_RESULT_SUCCESS)
                return false;
            uint32_t n = 0;
            std::vector<SpvReflectInterfaceVariable *> vars;
            if (input)
            {
                spvReflectEnumerateInputVariables(&m, &n, nullptr);
                vars.resize(n);
                spvReflectEnumerateInputVariables(&m, &n, vars.data());
            }
            else
            {
                spvReflectEnumerateOutputVariables(&m, &n, nullptr);
                vars.resize(n);
                spvReflectEnumerateOutputVariables(&m, &n, vars.data());
            }
            for (const SpvReflectInterfaceVariable *v : vars)
            {
                if (v->built_in != -1)
                    continue;
                uint32_t slots = 1;
                // the outer array of hull/domain/geometry inputs (and hull outputs) is per vertex, not locations
                for (uint32_t d = per_vertex ? 1 : 0; d < v->array.dims_count; ++d)
                    slots *= v->array.dims[d];
                if (v->type_description && (v->type_description->type_flags & SPV_REFLECT_TYPE_FLAG_MATRIX))
                    slots *= v->numeric.matrix.column_count;
                out.push_back({v->word_offset.location, v->location, slots});
            }
            spvReflectDestroyShaderModule(&m);
            return true;
        }

        // D3D11 links stages by signature register, which FXC assigns in declaration order, not by semantic
        // name. A mod pair that renames semantics between stages still works on Windows: Parallax Reflex
        // Sights' models_reflex_reticle.vs writes T/B/N to TEXCOORD2-4, the pixel shader reads them as
        // TEXCOORD3-5, and the red dot was sampled off its texture here. When the consumer reads a location
        // the producer never writes and both sides declare the same number of variables of the same sizes,
        // the inputs are matched to the outputs in order, as the registers would be.
        void link_by_register_order(const std::vector<IoVar> &outs, std::vector<IoVar> &ins)
        {
            if (outs.empty() || outs.size() != ins.size())
                return;
            auto by_location = [](const IoVar &x, const IoVar &y) { return x.location < y.location; };
            std::vector<IoVar> o = outs;
            std::sort(o.begin(), o.end(), by_location);
            bool unmatched = false;
            for (const IoVar &in : ins)
                unmatched |= std::find_if(o.begin(), o.end(), [&](const IoVar &x) { return x.location == in.location; }) == o.end();
            if (!unmatched)
                return;
            std::vector<size_t> order(ins.size());
            for (size_t i = 0; i < order.size(); ++i)
                order[i] = i;
            std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return ins[x].location < ins[y].location; });
            for (size_t i = 0; i < order.size(); ++i)
                if (ins[order[i]].slots != o[i].slots)
                    return;
            for (size_t i = 0; i < order.size(); ++i)
                ins[order[i]].location = o[i].location;
            static std::atomic<int> logged{0};
            if (logged++ < 8)
                log("* vk: stage interface semantics differ; linked %zu variables by declaration order as D3D11 does", ins.size());
        }

        // D3DCompile gives each semantic a fixed canonical location (vkShader.cpp), up to 29, which is more
        // than the 16 locations Vulkan guarantees per interface (RADV: maxGeometryInputComponents = 64).
        // A program knows both sides of each interface, so it renumbers the locations densely there, keeping
        // the canonical order (consecutive locations of an array stay consecutive).
        bool pack_interstage_locations(std::vector<uint32_t> (&code)[size_t(Stage::Count)])
        {
            std::vector<size_t> chain;
            for (Stage s : {Stage::Vertex, Stage::Hull, Stage::Domain, Stage::Geometry, Stage::Pixel})
                if (!code[size_t(s)].empty())
                    chain.push_back(size_t(s));
            auto per_vertex_in = [](size_t s) { return s == size_t(Stage::Hull) || s == size_t(Stage::Domain) || s == size_t(Stage::Geometry); };
            // interface k sits in front of chain[k]; interface 0 has no producer unless the chain starts
            // with the vertex shader (whose inputs follow the input layout instead)
            for (size_t k = chain.empty() || chain[0] == size_t(Stage::Vertex) ? 1 : 0; k <= chain.size(); ++k)
            {
                const size_t prod = k > 0 ? chain[k - 1] : SIZE_MAX;
                const size_t cons = k < chain.size() ? chain[k] : SIZE_MAX;
                if (prod == size_t(Stage::Pixel))
                    break;
                std::vector<IoVar> outs, ins;
                if (prod != SIZE_MAX && !io_vars(code[prod], false, prod == size_t(Stage::Hull), outs))
                    return false;
                if (cons != SIZE_MAX && !io_vars(code[cons], true, per_vertex_in(cons), ins))
                    return false;
                link_by_register_order(outs, ins);
                std::vector<uint32_t> used;
                for (const auto *list : {&outs, &ins})
                    for (const IoVar &v : *list)
                        for (uint32_t i = 0; i < v.slots; ++i)
                            used.push_back(v.location + i);
                std::sort(used.begin(), used.end());
                used.erase(std::unique(used.begin(), used.end()), used.end());
                auto dense = [&used](uint32_t loc) { return uint32_t(std::lower_bound(used.begin(), used.end(), loc) - used.begin()); };
                for (const IoVar &v : outs)
                    code[prod][v.word] = dense(v.location);
                for (const IoVar &v : ins)
                    code[cons][v.word] = dense(v.location);
            }
            return true;
        }

        // Linking a program on its first draw takes 3-25 ms (driver compile), a hitch whenever a new stage
        // combination appears. The driver's binaries of a linked program are kept on disk and reused by later
        // runs; the key covers the driver's binary identity and the exact SPIR-V and link flags of every stage,
        // so a stale or foreign entry is never matched, and an entry the driver rejects falls back to SPIR-V.
        // XR_VK_NO_SHADER_CACHE=1 turns it off.
        std::string binary_cache_dir()
        {
            static const std::string dir = []() -> std::string {
                if (getenv("XR_VK_NO_SHADER_CACHE"))
                    return {};
                const char *xdg = getenv("XDG_CACHE_HOME");
                const char *home = getenv("HOME");
                std::string d = xdg && *xdg ? xdg : home ? std::string(home) + "/.cache" : std::string();
                if (d.empty())
                    return {};
                d += "/xray-native/vk-shader-objects";
                std::error_code ec;
                std::filesystem::create_directories(d, ec);
                return ec ? std::string() : d;
            }();
            return dir;
        }

        std::string binary_cache_path(const std::vector<VkShaderCreateInfoEXT> &infos, const std::vector<VkDescriptorSetLayoutBinding> &bindings)
        {
            const std::string dir = binary_cache_dir();
            if (dir.empty())
                return {};
            uint64_t h = 1469598103934665603ull; // FNV-1a
            auto mix = [&h](const void *p, size_t n) {
                for (size_t i = 0; i < n; ++i)
                    h = (h ^ static_cast<const uint8_t *>(p)[i]) * 1099511628211ull;
            };
            Core *c = core();
            mix(c->shader_binary_uuid, sizeof(c->shader_binary_uuid));
            mix(&c->shader_binary_version, sizeof(c->shader_binary_version));
            // the binaries are made against the program's set layout, which differs between the two descriptor paths
            mix(&c->descriptor_sets, sizeof(c->descriptor_sets));
            // and so do the binding types (constant buffers are dynamic in sets mode up to a device limit)
            for (const VkDescriptorSetLayoutBinding &b : bindings)
            {
                mix(&b.binding, sizeof(b.binding));
                mix(&b.descriptorType, sizeof(b.descriptorType));
                mix(&b.descriptorCount, sizeof(b.descriptorCount));
                mix(&b.stageFlags, sizeof(b.stageFlags));
            }
            for (const VkShaderCreateInfoEXT &i : infos)
            {
                mix(&i.stage, sizeof(i.stage));
                mix(&i.nextStage, sizeof(i.nextStage));
                mix(&i.flags, sizeof(i.flags));
                mix(&i.codeSize, sizeof(i.codeSize));
                mix(i.pCode, i.codeSize);
            }
            char name[32];
            snprintf(name, sizeof(name), "/%016llx.bin", (unsigned long long)h);
            return dir + name;
        }

        bool create_from_cache(Core *c, const std::string &path, std::vector<VkShaderCreateInfoEXT> infos, std::vector<VkShaderEXT> &out)
        {
            if (path.empty())
                return false;
            std::ifstream f(path, std::ios::binary);
            if (!f)
                return false;
            std::vector<std::vector<char>> bins(infos.size());
            for (std::vector<char> &b : bins)
            {
                uint64_t n = 0;
                if (!f.read(reinterpret_cast<char *>(&n), sizeof(n)) || n == 0 || n > (64u << 20))
                    return false;
                b.resize(size_t(n));
                if (!f.read(b.data(), std::streamsize(n)))
                    return false;
            }
            for (size_t k = 0; k < infos.size(); ++k)
            {
                infos[k].codeType = VK_SHADER_CODE_TYPE_BINARY_EXT;
                infos[k].codeSize = bins[k].size();
                infos[k].pCode = bins[k].data();
            }
            std::fill(out.begin(), out.end(), VkShaderEXT(VK_NULL_HANDLE));
            if (c->ext.create_shaders(c->device, uint32_t(infos.size()), infos.data(), nullptr, out.data()) == VK_SUCCESS)
                return true;
            for (VkShaderEXT &s : out) // VK_INCOMPATIBLE_SHADER_BINARY_EXT and the like: rebuild from SPIR-V
                if (s)
                    c->ext.destroy_shader(c->device, s, nullptr), s = VK_NULL_HANDLE;
            return false;
        }

        void store_in_cache(Core *c, const std::string &path, const std::vector<VkShaderEXT> &shaders)
        {
            if (path.empty())
                return;
            std::string data;
            for (VkShaderEXT s : shaders)
            {
                size_t n = 0;
                if (c->ext.get_shader_binary(c->device, s, &n, nullptr) != VK_SUCCESS || n == 0)
                    return;
                std::vector<char> b(n);
                if (c->ext.get_shader_binary(c->device, s, &n, b.data()) != VK_SUCCESS)
                    return;
                const uint64_t n64 = n;
                data.append(reinterpret_cast<const char *>(&n64), sizeof(n64));
                data.append(b.data(), n);
            }
            // written whole under a temporary name, so a crash or a second game never leaves a torn entry
            const std::string tmp = path + "." + std::to_string(uint64_t(getpid()));
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                if (!f.write(data.data(), std::streamsize(data.size())))
                {
                    std::error_code ec;
                    std::filesystem::remove(tmp, ec);
                    return;
                }
            }
            std::error_code ec;
            std::filesystem::rename(tmp, path, ec);
        }

        // where the last create_program on this thread got its binaries, for the slow-link log: a slow link
        // from the disk cache points at the driver, a compiled one at a cold or rejected cache
        thread_local bool g_program_from_cache = false;

        std::unique_ptr<Program> create_program(const std::shared_ptr<const ShaderModule> (&stages)[size_t(Stage::Count)])
        {
            g_program_from_cache = false;
            Core *c = core();
            auto p = std::make_unique<Program>();
            uint32_t descriptors = 0;
            for (size_t s = 0; s < size_t(Stage::Count); ++s)
            {
                p->modules[s] = stages[s];
                if (!stages[s])
                    continue;
                for (const ShaderResource &r : stages[s]->info.resources)
                {
                    VkDescriptorSetLayoutBinding b{};
                    b.binding = r.binding;
                    b.descriptorType = r.descriptor;
                    b.descriptorCount = r.count;
                    b.stageFlags = vk_stage(Stage(s));
                    Program::Slot slot{};
                    decode_binding(b.binding, slot.stage, slot.cls, slot.reg);
                    p->bindings.push_back(b);
                    p->resources.push_back(&r);
                    p->slots.push_back(slot);
                    descriptors += r.count;
                }
            }
            // descriptor sets: constant buffers become dynamic up to the device limit, in binding order
            p->dynamic_index.assign(p->bindings.size(), -1);
            if (c->descriptor_sets)
            {
                std::vector<size_t> order(p->bindings.size());
                for (size_t i = 0; i < order.size(); ++i)
                    order[i] = i;
                std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return p->bindings[a].binding < p->bindings[b].binding; });
                for (size_t i : order)
                    if (p->bindings[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && p->bindings[i].descriptorCount == 1 &&
                        p->dynamic_count < c->max_dynamic_uniform_buffers)
                    {
                        p->bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                        p->dynamic_index[i] = int32_t(p->dynamic_count++);
                    }
            }
            if (!c->descriptor_sets && descriptors > c->max_push_descriptors)
            {
                log("! vk: program needs %u descriptors, the push-descriptor limit is %u", descriptors, c->max_push_descriptors);
                return nullptr;
            }
            VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            sli.flags = c->descriptor_sets ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            sli.bindingCount = uint32_t(p->bindings.size());
            sli.pBindings = p->bindings.data();
            XRVK_CHECK(vkCreateDescriptorSetLayout(c->device, &sli, nullptr, &p->set_layout));
            VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pli.setLayoutCount = 1;
            pli.pSetLayouts = &p->set_layout;
            XRVK_CHECK(vkCreatePipelineLayout(c->device, &pli, nullptr, &p->layout));

            std::vector<uint32_t> code[size_t(Stage::Count)]; // this program's copies (locations packed)
            for (size_t s = 0; s < size_t(Stage::Count); ++s)
                if (stages[s])
                    code[s] = stages[s]->code;
            if (!pack_interstage_locations(code))
            {
                log("! vk: program: SPIR-V reflection of the stage interfaces failed");
                return nullptr;
            }
            std::vector<VkShaderCreateInfoEXT> infos;
            std::vector<size_t> which;
            for (size_t s = 0; s < size_t(Stage::Count); ++s)
            {
                if (!stages[s])
                    continue;
                VkShaderCreateInfoEXT i{VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
                i.stage = vk_stage(Stage(s));
                i.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT;
                i.codeSize = code[s].size() * 4;
                i.pCode = code[s].data();
                i.pName = "main";
                i.setLayoutCount = 1;
                i.pSetLayouts = &p->set_layout;
                infos.push_back(i);
                which.push_back(s);
            }
            if (infos.empty())
                return nullptr;
            for (size_t k = 0; k < infos.size(); ++k)
            {
                // the next stage of this program; a last pre-rasterization stage can be followed by a pixel shader
                if (which[k] == size_t(Stage::Pixel) || which[k] == size_t(Stage::Compute))
                    continue;
                // a hull shader is always followed by a domain shader, even in a program without one
                infos[k].nextStage = which[k] == size_t(Stage::Hull) ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
                                     : k + 1 < infos.size()            ? infos[k + 1].stage
                                                                       : VK_SHADER_STAGE_FRAGMENT_BIT;
                if (infos.size() > 1)
                    infos[k].flags |= VK_SHADER_CREATE_LINK_STAGE_BIT_EXT;
            }
            if (infos.size() > 1)
                infos.back().flags |= VK_SHADER_CREATE_LINK_STAGE_BIT_EXT;
            std::vector<VkShaderEXT> out(infos.size());
            const std::string cached = binary_cache_path(infos, p->bindings);
            if (create_from_cache(c, cached, infos, out))
            {
                g_program_from_cache = true;
                for (size_t k = 0; k < which.size(); ++k)
                    p->shaders[which[k]] = out[k];
                return p;
            }
            const VkResult r = c->ext.create_shaders(c->device, uint32_t(infos.size()), infos.data(), nullptr, out.data());
            if (r != VK_SUCCESS)
            {
                std::string names;
                for (size_t s : which)
                    names += std::string(names.empty() ? "" : "+") + stage_name(Stage(s));
                log("! vk: vkCreateShadersEXT (%s) failed: %d", names.c_str(), int(r));
                for (VkShaderEXT s : out)
                    if (s)
                        c->ext.destroy_shader(c->device, s, nullptr);
                return nullptr;
            }
            store_in_cache(c, cached, out);
            for (size_t k = 0; k < which.size(); ++k)
                p->shaders[which[k]] = out[k];
            return p;
        }

        // Prelink. With a cold disk cache (first install, new SPIR-V, new driver) the programs of a level are
        // compiled on their first draw right after the load: up to 200 ms each, seconds of hitches. Every
        // linked combination is recorded by the content of its stages in a list next to the binary cache;
        // once the modules of a listed combination exist again, a worker links it during the loading screen.
        // The draw thread is unchanged: a program the worker has not finished is linked there as before.
        // XR_VK_NO_PRELINK=1 turns it off (no list, no worker).
        using StageHashes = std::array<uint64_t, size_t(Stage::Count)>; // content hash per stage, 0: unbound

        bool prelink_enabled()
        {
            static const bool on = !getenv("XR_VK_NO_PRELINK") && !binary_cache_dir().empty();
            return on;
        }

        // stable across runs, unlike module ids; the input SPIR-V, which the reflection is made from as well
        uint64_t content_hash(Stage stage, const void *data, size_t size)
        {
            uint64_t h = 0x243f6a8885a308d3ull ^ (uint64_t(stage) << 56) ^ size;
            const auto *b = static_cast<const uint8_t *>(data);
            size_t i = 0;
            for (; i + 8 <= size; i += 8) // a word at a time: thousands of shaders are hashed during a load
            {
                uint64_t w;
                memcpy(&w, b + i, 8);
                h ^= w * 0x9e3779b97f4a7c15ull;
                h = ((h << 31) | (h >> 33)) * 0xbf58476d1ce4e5b9ull;
            }
            for (; i < size; ++i)
                h = (h ^ b[i]) * 1099511628211ull;
            h ^= h >> 30;
            h *= 0xbf58476d1ce4e5b9ull;
            h ^= h >> 27;
            h *= 0x94d049bb133111ebull;
            return (h ^ (h >> 31)) | 1; // never 0, the unbound stage
        }

        struct StageHashesHash
        {
            size_t operator()(const StageHashes &k) const
            {
                uint64_t h = 0;
                for (uint64_t v : k)
                    h = (h ^ v) * 0x9e3779b97f4a7c15ull;
                return size_t(h ^ (h >> 32));
            }
        };

        // The combinations of every run, one list per user (shared by the devices of this process). File:
        // magic, count, count StageHashes; the oldest-used entries go beyond kMaxListed (stale SPIR-V).
        constexpr char kListMagic[8] = {'X', 'R', 'V', 'K', 'P', 'L', '0', '1'};
        constexpr size_t kMaxListed = 16384;

        struct LinkList
        {
            std::mutex lock; // taken inside ProgramCache::lock; nothing is taken inside it
            std::string path;
            std::unordered_map<StageHashes, uint64_t, StageHashesHash> used; // -> last use (a clock tick)
            uint64_t clock = 0;
            bool loaded = false, dirty = false;
        };

        LinkList &link_list()
        {
            // never freed: a worker of a device leaked at exit may still use it during static destruction
            static LinkList *l = [] {
                auto *x = new LinkList();
                x->path = binary_cache_dir() + "/programs.list";
                return x;
            }();
            return *l;
        }

        void load_link_list(LinkList &l) // under l.lock; a short or foreign file is ignored (and rewritten)
        {
            l.loaded = true;
            std::ifstream f(l.path, std::ios::binary);
            char magic[sizeof(kListMagic)];
            uint64_t n = 0;
            if (!f || !f.read(magic, sizeof(magic)) || memcmp(magic, kListMagic, sizeof(magic)) ||
                !f.read(reinterpret_cast<char *>(&n), sizeof(n)) || n > kMaxListed)
                return;
            std::vector<StageHashes> v(static_cast<size_t>(n));
            if (n && !f.read(reinterpret_cast<char *>(v.data()), std::streamsize(n * sizeof(StageHashes))))
                return;
            if (f.peek() != std::ifstream::traits_type::eof())
                return;
            for (const StageHashes &k : v)
                if (k != StageHashes{})
                    l.used.emplace(k, ++l.clock); // file order is use order
        }

        // true when the combination is new to the list
        bool record_link(const StageHashes &k)
        {
            LinkList &l = link_list();
            std::lock_guard<std::mutex> g(l.lock);
            if (!l.loaded)
                load_link_list(l);
            auto [it, added] = l.used.emplace(k, 0);
            it->second = ++l.clock;
            l.dirty |= added;
            return added;
        }

        std::vector<StageHashes> link_list_snapshot()
        {
            LinkList &l = link_list();
            std::lock_guard<std::mutex> g(l.lock);
            if (!l.loaded)
                load_link_list(l);
            std::vector<StageHashes> v;
            v.reserve(l.used.size());
            for (const auto &e : l.used)
                v.push_back(e.first);
            return v;
        }

        // written whole under a temporary name like store_in_cache; on the worker, never on the draw thread
        void flush_link_list()
        {
            LinkList &l = link_list();
            std::vector<std::pair<uint64_t, StageHashes>> v;
            {
                std::lock_guard<std::mutex> g(l.lock);
                if (!l.dirty)
                    return;
                l.dirty = false;
                v.reserve(l.used.size());
                for (const auto &e : l.used)
                    v.push_back({e.second, e.first});
            }
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            if (v.size() > kMaxListed)
            {
                const size_t drop = v.size() - kMaxListed;
                std::lock_guard<std::mutex> g(l.lock);
                for (size_t i = 0; i < drop; ++i)
                    if (auto it = l.used.find(v[i].second); it != l.used.end() && it->second == v[i].first)
                        l.used.erase(it);
                v.erase(v.begin(), v.begin() + std::ptrdiff_t(drop));
            }
            std::string data(kListMagic, sizeof(kListMagic));
            const uint64_t n = v.size();
            data.append(reinterpret_cast<const char *>(&n), sizeof(n));
            for (const auto &e : v)
                data.append(reinterpret_cast<const char *>(e.second.data()), sizeof(StageHashes));
            static std::atomic<uint64_t> serial{0}; // two devices' workers may write at once
            const std::string tmp = l.path + "." + std::to_string(uint64_t(getpid())) + "." + std::to_string(serial++);
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                if (!f.write(data.data(), std::streamsize(data.size())))
                {
                    std::error_code ec;
                    std::filesystem::remove(tmp, ec);
                    return;
                }
            }
            std::error_code ec;
            std::filesystem::rename(tmp, l.path, ec);
        }

        void wake_worker(ProgramCache &pc, bool registered, bool list_changed)
        {
            {
                std::lock_guard<std::mutex> g(pc.worker_lock);
                pc.registered += registered;
                pc.list_changed |= list_changed;
            }
            pc.wake.notify_one();
        }

        // Links every listed combination whose stage modules are all alive and that the cache lacks.
        void prelink(Device *dev)
        {
            ProgramCache &pc = *dev->programs;
            if (!core())
                return;
            const std::vector<StageHashes> list = link_list_snapshot();
            std::vector<std::pair<StageHashes, std::array<uint64_t, size_t(Stage::Count)>>> todo;
            {
                std::lock_guard<std::mutex> g(pc.modules_lock);
                for (const StageHashes &h : list)
                {
                    std::array<uint64_t, size_t(Stage::Count)> key{};
                    bool ok = true;
                    for (size_t s = 0; s < key.size() && ok; ++s)
                    {
                        if (!h[s])
                            continue;
                        auto it = pc.by_hash.find(h[s]);
                        ok = it != pc.by_hash.end() && !it->second.module.expired();
                        if (ok)
                            key[s] = it->second.id;
                    }
                    if (ok)
                        todo.push_back({h, key});
                }
            }
            const auto t0 = std::chrono::steady_clock::now();
            size_t linked = 0, from_cache = 0;
            for (const auto &[h, key] : todo)
            {
                if (pc.stop)
                    break;
                {
                    std::lock_guard<std::mutex> g(pc.lock);
                    if (pc.programs.count(key))
                        continue;
                }
                std::shared_ptr<const ShaderModule> stages[size_t(Stage::Count)];
                bool ok = true;
                {
                    std::lock_guard<std::mutex> g(pc.modules_lock);
                    for (size_t s = 0; s < key.size() && ok; ++s)
                    {
                        if (!key[s])
                            continue;
                        auto it = pc.by_hash.find(h[s]);
                        ok = it != pc.by_hash.end() && it->second.id == key[s] && (stages[s] = it->second.module.lock()) &&
                             stages[s]->info.stage == Stage(s);
                    }
                }
                if (!ok)
                    continue;
                // no lock held: the draw thread may link the same program meanwhile, the second one is dropped
                std::unique_ptr<Program> p = create_program(stages);
                if (!p)
                    continue; // left to the draw thread, which caches (and has logged) the failure as before
                const bool cached = g_program_from_cache;
                bool inserted = false;
                {
                    std::lock_guard<std::mutex> g(pc.lock);
                    if (!pc.programs.count(key))
                    {
                        // forget_shader_module unregisters before it takes `lock` to drop programs: a module
                        // still registered here gets this program dropped too, one that is not would leave
                        // a program under a dead id
                        std::lock_guard<std::mutex> m(pc.modules_lock);
                        inserted = std::all_of(key.begin(), key.end(), [&](uint64_t id) { return !id || pc.hash_of.count(id); });
                        if (inserted)
                            pc.programs.emplace(key, std::move(p));
                    }
                }
                // a dropped program was never recorded into a command buffer: destroyed at once, outside the lock
                p.reset();
                if (inserted)
                {
                    ++linked;
                    from_cache += cached;
                    record_link(h);
                }
            }
            if (linked)
                log("* vk: prelinked %zu programs in %.0f ms on a worker (%zu from the disk cache)", linked,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), from_cache);
        }

        void prelink_worker(Device *dev)
        {
            ProgramCache &pc = *dev->programs;
            setpriority(PRIO_PROCESS, 0, 10); // Linux: this thread only; it must not take time from the game
            pthread_setname_np(pthread_self(), "xrvk-prelink");
            uint64_t scanned = 0;
            std::unique_lock<std::mutex> lk(pc.worker_lock);
            while (!pc.stop)
            {
                pc.wake.wait(lk, [&] { return pc.stop || pc.registered != scanned || pc.list_changed; });
                // new links come in bursts: one list write a second after one, the list is in no hurry
                if (pc.registered == scanned)
                    pc.wake.wait_for(lk, std::chrono::seconds(1), [&] { return pc.stop || pc.registered != scanned; });
                // the CreateXShader calls of a level load: one scan once they pause (or every 0.5 s of a long load)
                const auto cap = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                for (uint64_t r = pc.registered; r != scanned && !pc.stop && std::chrono::steady_clock::now() < cap; r = pc.registered)
                    if (!pc.wake.wait_for(lk, std::chrono::milliseconds(30), [&] { return pc.stop || pc.registered != r; }))
                        break;
                if (pc.stop)
                    break;
                const bool scan = pc.registered != scanned;
                scanned = pc.registered;
                pc.list_changed = false;
                lk.unlock();
                if (scan)
                    prelink(dev);
                flush_link_list();
                lk.lock();
            }
            lk.unlock();
            flush_link_list();
        }

        void register_module(ID3D11Device *device, uint64_t hash, const std::shared_ptr<const ShaderModule> &m)
        {
            auto *dev = static_cast<Device *>(device);
            if (!dev || !dev->programs)
                return;
            ProgramCache &pc = *dev->programs;
            {
                std::lock_guard<std::mutex> g(pc.modules_lock);
                pc.by_hash[hash] = {m->id, m};
                pc.hash_of[m->id] = hash;
            }
            {
                std::lock_guard<std::mutex> g(pc.worker_lock);
                if (!pc.worker.joinable() && !pc.stop)
                    pc.worker = std::thread(prelink_worker, dev);
            }
            wake_worker(pc, true, false);
        }

        // one counter for every shader type: a static inside the template below would give each stage its own
        // sequence, and forget_shader_module / the state tracer match module ids without looking at the stage
        std::atomic<uint64_t> next_shader_module_id{1};

        template <class T>
        HRESULT create_shader(ID3D11Device *dev, Stage stage, const void *code, SIZE_T size, T **out)
        {
            if (!out)
                return S_FALSE; // D3D11: validate only
            *out = nullptr;
            // anything else (DXBC from the R4 renderer's cache) is rejected so the engine recompiles
            if (!is_spirv(code, size))
                return E_INVALIDARG;
            auto m = std::make_shared<ShaderModule>();
            std::string error;
            if (!reflect_spirv(code, size, m->info, error))
            {
                log("! vk: Create%sShader: %s", stage_name(stage), error.c_str());
                return E_INVALIDARG;
            }
            if (m->info.stage != stage)
            {
                log("! vk: Create%sShader: the bytecode is a %s shader", stage_name(stage), stage_name(m->info.stage));
                return E_INVALIDARG;
            }
            m->code = strip_reflection_info(code, size);
            m->id = next_shader_module_id++;
            if (prelink_enabled())
                register_module(dev, content_hash(stage, code, size), m);
            auto *s = new Shader<T>();
            s->xrvk_device = dev;
            s->module = std::move(m);
            *out = s;
            return S_OK;
        }
    } // namespace

    void forget_shader_module(ID3D11Device *device, uint64_t module_id)
    {
        auto *dev = static_cast<Device *>(device);
        if (!dev || !dev->programs || !module_id)
            return;
        if (prelink_enabled())
        {
            // before the programs go: the worker never inserts a program of an unregistered module
            ProgramCache &pc = *dev->programs;
            std::lock_guard<std::mutex> g(pc.modules_lock);
            if (auto h = pc.hash_of.find(module_id); h != pc.hash_of.end())
            {
                if (auto it = pc.by_hash.find(h->second); it != pc.by_hash.end() && it->second.id == module_id)
                    pc.by_hash.erase(it);
                pc.hash_of.erase(h);
            }
        }
        // the programs leave the cache now (no context binds a released shader); their Vulkan objects and
        // memory go once the GPU finished the recorded frames, after which every context's state_cb has
        // changed, so a stale bound_program pointer is never compared with a new program at its address
        auto dead = std::make_shared<std::vector<std::unique_ptr<Program>>>();
        {
            std::lock_guard<std::mutex> g(dev->programs->lock);
            auto &m = dev->programs->programs;
            for (auto it = m.begin(); it != m.end();)
            {
                if (std::find(it->first.begin(), it->first.end(), module_id) != it->first.end())
                {
                    dead->push_back(std::move(it->second));
                    it = m.erase(it);
                }
                else
                    ++it;
            }
        }
        if (dead->empty())
            return;
        dev->program_generation.fetch_add(1, std::memory_order_release);
        if (Core *c = core())
            c->defer([dead] { dead->clear(); });
        // without a core the programs hold no Vulkan objects (Program::~Program returns early)
    }

    const Program *Device::program(const std::shared_ptr<const ShaderModule> (&stages)[size_t(Stage::Count)])
    {
        std::array<uint64_t, size_t(Stage::Count)> key{};
        for (size_t s = 0; s < key.size(); ++s)
            key[s] = stages[s] ? stages[s]->id : 0;
        std::lock_guard<std::mutex> g(programs->lock);
        auto it = programs->programs.find(key);
        if (it == programs->programs.end())
        {
            // linking runs on the draw thread the first time a stage combination is drawn unless the prelink
            // worker was first: a slow one is a hitch
            const auto t0 = std::chrono::steady_clock::now();
            it = programs->programs.emplace(key, create_program(stages)).first; // a failure is cached as null
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            static std::atomic<int> slow{0};
            if (ms > 2.0 && slow++ < 200)
                log("* vk: program %zu linked on first draw in %.1f ms (%s)", programs->programs.size(), ms,
                    g_program_from_cache ? "disk cache" : "compiled");
            if (it->second && prelink_enabled())
            {
                // recorded for the next run's prelink, by content; the file is written by the worker
                StageHashes h{};
                bool known = true;
                {
                    std::lock_guard<std::mutex> m(programs->modules_lock);
                    for (size_t s = 0; s < key.size() && known; ++s)
                        if (key[s])
                        {
                            auto hit = programs->hash_of.find(key[s]);
                            known = hit != programs->hash_of.end();
                            if (known)
                                h[s] = hit->second;
                        }
                }
                if (known && record_link(h))
                    wake_worker(*programs, false, true);
            }
        }
        return it->second.get();
    }
} // namespace xrvk

using namespace xrvk;

HRESULT ID3D11Device::CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *, ID3D11VertexShader **ppVertexShader)
{
    if (ppVertexShader)
        *ppVertexShader = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    return create_shader(this, Stage::Vertex, pShaderBytecode, BytecodeLength, ppVertexShader);
}
HRESULT ID3D11Device::CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *, ID3D11HullShader **ppHullShader)
{
    if (ppHullShader)
        *ppHullShader = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    return create_shader(this, Stage::Hull, pShaderBytecode, BytecodeLength, ppHullShader);
}
HRESULT ID3D11Device::CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *, ID3D11DomainShader **ppDomainShader)
{
    if (ppDomainShader)
        *ppDomainShader = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    return create_shader(this, Stage::Domain, pShaderBytecode, BytecodeLength, ppDomainShader);
}
HRESULT ID3D11Device::CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *, ID3D11GeometryShader **ppGeometryShader)
{
    if (ppGeometryShader)
        *ppGeometryShader = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    return create_shader(this, Stage::Geometry, pShaderBytecode, BytecodeLength, ppGeometryShader);
}
HRESULT ID3D11Device::CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *, ID3D11PixelShader **ppPixelShader)
{
    if (ppPixelShader)
        *ppPixelShader = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    return create_shader(this, Stage::Pixel, pShaderBytecode, BytecodeLength, ppPixelShader);
}
HRESULT ID3D11Device::CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *, ID3D11ComputeShader **ppComputeShader)
{
    if (ppComputeShader)
        *ppComputeShader = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    return create_shader(this, Stage::Compute, pShaderBytecode, BytecodeLength, ppComputeShader);
}
