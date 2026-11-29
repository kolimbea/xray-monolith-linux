#pragma once
// Microsoft::WRL::ComPtr for the Linux build: the subset the renderer uses (Get, Reset, Detach,
// GetAddressOf, ReleaseAndGetAddressOf, operator& releasing first as WRL's does, As via __uuidof). T is any type
// with COM-style AddRef/Release, such as the D3D11 objects of Layers/xrRenderVK.
#include <utility>

namespace Microsoft::WRL
{
    template <typename T>
    class ComPtr
    {
    public:
        ComPtr() = default;
        ComPtr(T *p) : m_ptr(p)
        {
            if (m_ptr)
                m_ptr->AddRef();
        }
        ComPtr(const ComPtr &other) : ComPtr(other.m_ptr)
        {
        }
        ComPtr(ComPtr &&other) noexcept : m_ptr(std::exchange(other.m_ptr, nullptr))
        {
        }
        ~ComPtr()
        {
            Reset();
        }

        ComPtr &operator=(const ComPtr &other)
        {
            ComPtr(other).Swap(*this);
            return *this;
        }
        ComPtr &operator=(ComPtr &&other) noexcept
        {
            ComPtr(std::move(other)).Swap(*this);
            return *this;
        }
        ComPtr &operator=(T *p)
        {
            ComPtr(p).Swap(*this);
            return *this;
        }

        T *Get() const
        {
            return m_ptr;
        }
        T *operator->() const
        {
            return m_ptr;
        }
        explicit operator bool() const
        {
            return m_ptr != nullptr;
        }
        T **GetAddressOf()
        {
            return &m_ptr;
        }
        T *const *GetAddressOf() const
        {
            return &m_ptr;
        }
        T **ReleaseAndGetAddressOf()
        {
            Reset();
            return &m_ptr;
        }
        T **operator&()
        {
            return ReleaseAndGetAddressOf();
        }
        T *Detach()
        {
            return std::exchange(m_ptr, nullptr);
        }
        void Attach(T *p)
        {
            Reset();
            m_ptr = p;
        }
        unsigned long Reset()
        {
            T *p = std::exchange(m_ptr, nullptr);
            return p ? p->Release() : 0;
        }
        void Swap(ComPtr &other) noexcept
        {
            std::swap(m_ptr, other.m_ptr);
        }
        template <typename U>
        long As(ComPtr<U> *other) const
        {
            if (!m_ptr)
                return long(0x80004003L); // E_POINTER
            return m_ptr->QueryInterface(__uuidof(U), reinterpret_cast<void **>(other->ReleaseAndGetAddressOf()));
        }

    private:
        T *m_ptr = nullptr;
    };
}
