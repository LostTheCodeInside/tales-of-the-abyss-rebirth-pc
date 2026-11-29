// COM helpers for the WebView2 interfaces and callbacks, in place of WRL: the launcher also builds with clang-cl
// against xwin's Windows SDK (tools/remote_build.py), which has no WRL.
#pragma once

#include <windows.h>
#include <unknwn.h>

#include <atomic>
#include <cstddef>
#include <functional>
#include <utility>

// An owning interface pointer.
template <typename T>
class Com
{
public:
    Com() = default;
    Com(std::nullptr_t) {}
    Com(const Com &other) : m_p(other.m_p)
    {
        if (m_p)
            m_p->AddRef();
    }
    Com(Com &&other) noexcept : m_p(std::exchange(other.m_p, nullptr)) {}
    ~Com() { reset(); }
    Com &operator=(Com other) noexcept
    {
        std::swap(m_p, other.m_p);
        return *this;
    }

    // Takes over the reference the caller holds.
    static Com adopt(T *p)
    {
        Com com;
        com.m_p = p;
        return com;
    }

    void reset()
    {
        if (m_p)
            std::exchange(m_p, nullptr)->Release();
    }
    T *get() const { return m_p; }
    T *operator->() const { return m_p; }
    explicit operator bool() const { return m_p != nullptr; }
    T **put()
    {
        reset();
        return &m_p;
    }

    // QueryInterface; empty when the object does not implement U (an older WebView2 runtime).
    template <typename U>
    Com<U> as() const
    {
        Com<U> other;
        if (m_p)
            m_p->QueryInterface(__uuidof(U), reinterpret_cast<void **>(other.put()));
        return other;
    }

private:
    T *m_p = nullptr;
};

// A callback interface (IUnknown plus one Invoke, as every ICoreWebView2...Handler is) around a function.
template <typename Interface, typename... Args>
class Callback final : public Interface
{
public:
    template <typename F>
    explicit Callback(F &&function) : m_function(std::forward<F>(function))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(Interface))
        {
            *out = static_cast<Interface *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG refs = --m_refs;
        if (refs == 0)
            delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Args... args) override { return m_function(args...); }

private:
    std::atomic<ULONG> m_refs{1};
    std::function<HRESULT(Args...)> m_function;
};

namespace com_detail
{
    template <typename Method>
    struct Invoke;
    template <typename C, typename... Args>
    struct Invoke<HRESULT (STDMETHODCALLTYPE C::*)(Args...)>
    {
        template <typename Interface>
        using Handler = Callback<Interface, Args...>;
    };
}

// callback<ICoreWebView2...Handler>([](...) -> HRESULT { ... }): the arguments come from the interface's Invoke.
template <typename Interface, typename F>
Com<Interface> callback(F &&function)
{
    using Handler = typename com_detail::Invoke<decltype(&Interface::Invoke)>::template Handler<Interface>;
    return Com<Interface>::adopt(new Handler(std::forward<F>(function)));
}

// A string the callee allocated with CoTaskMemAlloc (WebView2's LPWSTR results).
class CoString
{
public:
    CoString() = default;
    CoString(const CoString &) = delete;
    CoString &operator=(const CoString &) = delete;
    ~CoString() { CoTaskMemFree(m_text); }
    LPWSTR *put()
    {
        CoTaskMemFree(m_text);
        m_text = nullptr;
        return &m_text;
    }
    const wchar_t *get() const { return m_text ? m_text : L""; }

private:
    LPWSTR m_text = nullptr;
};
