#pragma once
#include <functional>

#include <wayland-server-core.h>

namespace ryu {

// ---------------------------------------------------------------------------
// wl_listener wrapper: hook a std::function onto a wl_signal.
// ---------------------------------------------------------------------------
class Hook {
public:
    Hook() {
        in_.self = this;
        in_.l.notify = &Hook::notify;
        wl_list_init(&in_.l.link);
    }
    ~Hook() { disconnect(); }
    Hook(const Hook&) = delete;
    Hook& operator=(const Hook&) = delete;

    void connect(wl_signal* sig, std::function<void(void*)> fn) {
        disconnect();
        fn_ = std::move(fn);
        wl_signal_add(sig, &in_.l);
    }
    void disconnect() {
        if (!wl_list_empty(&in_.l.link)) {
            wl_list_remove(&in_.l.link);
            wl_list_init(&in_.l.link);
        }
    }
    bool connected() const { return !wl_list_empty(&in_.l.link); }

private:
    struct Inner {
        wl_listener l;
        Hook* self;
    } in_{};
    std::function<void(void*)> fn_;

    static void notify(wl_listener* l, void* data) {
        Inner* in = reinterpret_cast<Inner*>(l);  // l is the first member of a standard-layout struct
        auto fn = in->self->fn_;                   // copy: the hook may be destroyed by the callback
        fn(data);
    }
};

}  // namespace ryu
