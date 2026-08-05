#pragma once

namespace yddr::winapi {

class HookCatalog;
struct RealApis;

void register_error_hooks(HookCatalog& catalog, RealApis& real) noexcept;
void register_network_hooks(HookCatalog& catalog, RealApis& real) noexcept;
void register_file_device_hooks(HookCatalog& catalog, RealApis& real) noexcept;
void register_wait_sync_hooks(HookCatalog& catalog, RealApis& real) noexcept;
void register_thread_process_hooks(HookCatalog& catalog, RealApis& real) noexcept;
void register_module_exception_hooks(HookCatalog& catalog, RealApis& real) noexcept;
void register_memory_time_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
