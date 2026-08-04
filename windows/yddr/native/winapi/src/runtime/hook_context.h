#pragma once

namespace yddr::winapi {

bool hook_thread_inside() noexcept;
void set_hook_thread_inside(bool inside) noexcept;
bool hook_thread_suppressed() noexcept;
void set_hook_thread_suppressed(bool suppressed) noexcept;

class ScopedHookSuppression final {
public:
    ScopedHookSuppression() noexcept;
    ~ScopedHookSuppression();

    ScopedHookSuppression(const ScopedHookSuppression&) = delete;
    ScopedHookSuppression& operator=(const ScopedHookSuppression&) = delete;

private:
    bool previous_;
};

} // namespace yddr::winapi
