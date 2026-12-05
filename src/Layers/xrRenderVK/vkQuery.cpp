// Queries of the Vulkan backend (Query in vkObjects.h): D3D11_QUERY_EVENT on the frame timeline,
// D3D11_QUERY_OCCLUSION on Vulkan occlusion queries that follow the context's rendering scopes, and
// D3D11_QUERY_TIMESTAMP / _DISJOINT (the engine's gpu_timeline) on Vulkan timestamps, given in
// nanoseconds: the disjoint query reports a frequency of 1 GHz and never a disjoint interval.
#include "vkObjects.h"

#include <algorithm>

namespace xrvk
{
    bool Query::has_interface(REFIID r) const
    {
        return iid_in(r, {__uuidof(ID3D11DeviceChild), __uuidof(ID3D11Asynchronous), __uuidof(ID3D11Query)});
    }

    Query::~Query()
    {
        if (Core *c = core(); c && pool)
        {
            VkQueryPool p = pool;
            c->defer([c, p]
                     {
                         vkDestroyQueryPool(c->device, p, nullptr);
                     });
        }
    }

    void Context::begin_query_slot(VkCommandBuffer cb, Query *q)
    {
        if (q->used >= Query::kSlots)
        {
            static bool once = false;
            if (!once)
                log("! vk: occlusion query spans more than %u rendering scopes; the rest is not counted", Query::kSlots);
            once = true;
            return;
        }
        vkCmdBeginQuery(cb, q->pool, q->used++, core()->features.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
        q->slot_open = true;
    }
} // namespace xrvk

using namespace xrvk;

HRESULT ID3D11Device::CreateQuery(const D3D11_QUERY_DESC *pQueryDesc, ID3D11Query **ppQuery)
{
    if (ppQuery)
        *ppQuery = nullptr; // D3D11 clears the output, so a failed call never hands out garbage
    if (!pQueryDesc)
        return E_INVALIDARG;
    const D3D11_QUERY type = pQueryDesc->Query;
    const bool stamps = core()->timestamp_bits != 0;
    if (type != D3D11_QUERY_EVENT && type != D3D11_QUERY_OCCLUSION &&
        !(stamps && (type == D3D11_QUERY_TIMESTAMP || type == D3D11_QUERY_TIMESTAMP_DISJOINT)))
    {
        // asked again for every profiling scope (pipeline statistics): said once per type
        static bool said[32] = {};
        if (unsigned(type) < 32 && !said[type])
            log("! vk: CreateQuery: query type %d is not supported", int(type));
        if (unsigned(type) < 32)
            said[type] = true;
        return E_INVALIDARG;
    }
    if (!ppQuery)
        return S_FALSE;
    auto *q = new Query();
    q->xrvk_device = this;
    q->desc = *pQueryDesc;
    if (q->desc.Query == D3D11_QUERY_OCCLUSION)
    {
        VkQueryPoolCreateInfo pi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        pi.queryType = VK_QUERY_TYPE_OCCLUSION;
        pi.queryCount = Query::kSlots;
        XRVK_CHECK(vkCreateQueryPool(core()->device, &pi, nullptr, &q->pool));
        vkResetQueryPool(core()->device, q->pool, 0, Query::kSlots);
    }
    else if (q->desc.Query == D3D11_QUERY_TIMESTAMP)
    {
        VkQueryPoolCreateInfo pi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        pi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        pi.queryCount = 1;
        XRVK_CHECK(vkCreateQueryPool(core()->device, &pi, nullptr, &q->pool));
    }
    *ppQuery = q;
    return S_OK;
}

UINT ID3D11Asynchronous::GetDataSize()
{
    switch (static_cast<Query *>(static_cast<ID3D11Query *>(this))->desc.Query)
    {
    case D3D11_QUERY_EVENT:
        return sizeof(BOOL);
    case D3D11_QUERY_TIMESTAMP_DISJOINT:
        return sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT);
    default:
        return sizeof(UINT64);
    }
}

namespace
{
    // a host reset needs the slot's previous use to be finished on the GPU
    void wait_for_previous_use(Query *q)
    {
        Core *core_ = core();
        if (q->end_value <= core_->completed_value())
            return;
        core_->flush();
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &core_->timeline;
        wi.pValues = &q->end_value;
        XRVK_CHECK(vkWaitSemaphores(core_->device, &wi, UINT64_MAX));
    }
} // namespace

void ID3D11DeviceContext::Begin(ID3D11Asynchronous *pAsync)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *q = static_cast<Query *>(static_cast<ID3D11Query *>(pAsync));
    if (q && q->desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT)
    {
        q->active = true; // nothing on the GPU: Vulkan timestamps are never disjoint
        return;
    }
    if (!q || q->desc.Query != D3D11_QUERY_OCCLUSION)
        return; // D3D11: Begin is ignored for event and timestamp queries
    Core *core_ = core();
    if (q->active) // Begin twice: D3D11 restarts the query
        ID3D11DeviceContext::End(pAsync);
    // the previous use may still be in flight: its slots cannot be reset from the host before it ends
    wait_for_previous_use(q);
    vkResetQueryPool(core_->device, q->pool, 0, Query::kSlots);
    q->used = 0;
    q->active = true;
    q->end_value = 0;
    c->active_queries.push_back(q);
    if (c->rendering)
        c->begin_query_slot(core_->cmd(), q);
}

void ID3D11DeviceContext::End(ID3D11Asynchronous *pAsync)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *q = static_cast<Query *>(static_cast<ID3D11Query *>(pAsync));
    if (!q)
        return;
    if (q->desc.Query == D3D11_QUERY_OCCLUSION)
    {
        if (q->slot_open)
        {
            vkCmdEndQuery(core()->cmd(), q->pool, q->used - 1);
            q->slot_open = false;
        }
        q->active = false;
        c->active_queries.erase(std::remove(c->active_queries.begin(), c->active_queries.end(), q), c->active_queries.end());
    }
    else if (q->desc.Query == D3D11_QUERY_TIMESTAMP)
    {
        wait_for_previous_use(q);
        vkResetQueryPool(core()->device, q->pool, 0, 1);
        // after every command recorded before it, as D3D11's timestamp (allowed inside a rendering scope)
        vkCmdWriteTimestamp2(core()->cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, 0);
    }
    else if (q->desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT)
        q->active = false;
    q->end_value = core()->recording_value();
}

HRESULT ID3D11DeviceContext::GetData(ID3D11Asynchronous *pAsync, void *pData, UINT DataSize, UINT GetDataFlags)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *q = static_cast<Query *>(static_cast<ID3D11Query *>(pAsync));
    if (!q || q->active || !q->end_value)
        return DXGI_ERROR_INVALID_CALL;
    Core *c = core();
    if (q->end_value > c->completed_value())
    {
        // D3D11 flushes unless told not to, so a query of the frame being recorded completes eventually
        if (q->end_value == c->recording_value() && !(GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH))
            c->flush();
        ++c->query_polls;
        return S_FALSE;
    }
    if (q->desc.Query == D3D11_QUERY_EVENT)
    {
        if (pData && DataSize >= sizeof(BOOL))
            *static_cast<BOOL *>(pData) = TRUE;
        return S_OK;
    }
    if (q->desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT)
    {
        if (pData && DataSize >= sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT))
            *static_cast<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *>(pData) = {1000000000ull, FALSE};
        return S_OK;
    }
    if (q->desc.Query == D3D11_QUERY_TIMESTAMP)
    {
        uint64_t ticks = 0;
        XRVK_CHECK(vkGetQueryPoolResults(c->device, q->pool, 0, 1, sizeof(ticks), &ticks, sizeof(ticks), VK_QUERY_RESULT_64_BIT));
        if (c->timestamp_bits < 64)
            ticks &= (uint64_t(1) << c->timestamp_bits) - 1;
        if (pData && DataSize >= sizeof(UINT64))
            *static_cast<UINT64 *>(pData) = UINT64(double(ticks) * double(c->props.limits.timestampPeriod));
        return S_OK;
    }
    UINT64 samples = 0;
    if (q->used)
    {
        uint64_t r[Query::kSlots] = {};
        XRVK_CHECK(vkGetQueryPoolResults(c->device, q->pool, 0, q->used, sizeof(r), r, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT));
        for (uint32_t i = 0; i < q->used; ++i)
            samples += r[i];
    }
    if (pData && DataSize >= sizeof(UINT64))
        *static_cast<UINT64 *>(pData) = samples;
    else if (pData && DataSize >= sizeof(UINT))
        *static_cast<UINT *>(pData) = UINT(samples);
    return S_OK;
}
