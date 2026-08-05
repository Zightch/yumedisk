use std::collections::HashSet;
use std::mem::size_of;
use std::path::PathBuf;

use windows_sys::Win32::Foundation::CloseHandle;
use windows_sys::Win32::Foundation::GetLastError;
use windows_sys::Win32::Foundation::HMODULE;
use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
use windows_sys::Win32::System::Diagnostics::ToolHelp::CreateToolhelp32Snapshot;
use windows_sys::Win32::System::Diagnostics::ToolHelp::TH32CS_SNAPTHREAD;
use windows_sys::Win32::System::Diagnostics::ToolHelp::THREADENTRY32;
use windows_sys::Win32::System::Diagnostics::ToolHelp::Thread32First;
use windows_sys::Win32::System::Diagnostics::ToolHelp::Thread32Next;
use windows_sys::Win32::System::Memory::GetProcessHeaps;
use windows_sys::Win32::System::Memory::MEM_COMMIT;
use windows_sys::Win32::System::Memory::MEM_IMAGE;
use windows_sys::Win32::System::Memory::MEM_MAPPED;
use windows_sys::Win32::System::Memory::MEM_PRIVATE;
use windows_sys::Win32::System::Memory::MEM_RESERVE;
use windows_sys::Win32::System::Memory::MEMORY_BASIC_INFORMATION;
use windows_sys::Win32::System::Memory::VirtualQuery;
use windows_sys::Win32::System::ProcessStatus::K32EnumProcessModules;
use windows_sys::Win32::System::ProcessStatus::K32GetModuleFileNameExW;
use windows_sys::Win32::System::ProcessStatus::K32GetModuleInformation;
use windows_sys::Win32::System::ProcessStatus::K32GetProcessMemoryInfo;
use windows_sys::Win32::System::ProcessStatus::MODULEINFO;
use windows_sys::Win32::System::ProcessStatus::PROCESS_MEMORY_COUNTERS;
use windows_sys::Win32::System::ProcessStatus::PROCESS_MEMORY_COUNTERS_EX;
use windows_sys::Win32::System::SystemInformation::GetSystemInfo;
use windows_sys::Win32::System::SystemInformation::SYSTEM_INFO;
use windows_sys::Win32::System::Threading::GetCurrentProcess;
use windows_sys::Win32::System::Threading::GetCurrentProcessId;
use windows_sys::Win32::System::Threading::GetProcessHandleCount;
use windows_sys::Win32::System::Threading::GetProcessIoCounters;
use windows_sys::Win32::System::Threading::IO_COUNTERS;

use super::super::model::CaptureError;
use super::super::model::ModuleEnumeration;
use super::super::model::ObservedModule;
use super::super::model::ResourceCapture;
use crate::ProcessResourceSample;
use crate::process_sample_flag;

const MODULE_CAPACITY: usize = 4096;
const MODULE_PATH_CAPACITY: usize = 32_768;

pub(super) fn capture_resources() -> ResourceCapture {
    let mut sample = ProcessResourceSample::default();
    let mut errors = Vec::new();
    let process = unsafe { GetCurrentProcess() };

    let mut memory: PROCESS_MEMORY_COUNTERS_EX = unsafe { std::mem::zeroed() };
    memory.cb = size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32;
    let memory_ok = unsafe {
        K32GetProcessMemoryInfo(
            process,
            (&mut memory as *mut PROCESS_MEMORY_COUNTERS_EX).cast::<PROCESS_MEMORY_COUNTERS>(),
            size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32,
        )
    } != 0;
    if memory_ok {
        sample.working_set_bytes = memory.WorkingSetSize as u64;
        sample.private_bytes = memory.PrivateUsage as u64;
        sample.commit_bytes = memory.PagefileUsage as u64;
        sample.page_fault_count = u64::from(memory.PageFaultCount);
    } else {
        sample.flags |= process_sample_flag::RESOURCE_QUERY_DEGRADED;
        errors.push(last_error("K32GetProcessMemoryInfo"));
    }

    let mut handles = 0u32;
    if unsafe { GetProcessHandleCount(process, &mut handles) } != 0 {
        sample.handle_count = u64::from(handles);
    } else {
        sample.flags |= process_sample_flag::RESOURCE_QUERY_DEGRADED;
        errors.push(last_error("GetProcessHandleCount"));
    }

    let mut io: IO_COUNTERS = unsafe { std::mem::zeroed() };
    if unsafe { GetProcessIoCounters(process, &mut io) } != 0 {
        sample.read_operations = io.ReadOperationCount;
        sample.write_operations = io.WriteOperationCount;
        sample.other_operations = io.OtherOperationCount;
        sample.read_bytes = io.ReadTransferCount;
        sample.write_bytes = io.WriteTransferCount;
        sample.other_bytes = io.OtherTransferCount;
    } else {
        sample.flags |= process_sample_flag::RESOURCE_QUERY_DEGRADED;
        errors.push(last_error("GetProcessIoCounters"));
    }

    capture_virtual_memory(&mut sample, &mut errors);
    capture_thread_count(&mut sample, &mut errors);
    capture_heap_count(&mut sample, &mut errors);
    ResourceCapture { sample, errors }
}

pub(super) fn capture_modules() -> ModuleEnumeration {
    let process = unsafe { GetCurrentProcess() };
    let mut handles: Vec<HMODULE> = vec![std::ptr::null_mut(); MODULE_CAPACITY];
    let mut required_bytes = 0u32;
    let buffer_bytes = (handles.len() * size_of::<HMODULE>()) as u32;
    if unsafe {
        K32EnumProcessModules(
            process,
            handles.as_mut_ptr(),
            buffer_bytes,
            &mut required_bytes,
        )
    } == 0
    {
        return ModuleEnumeration {
            modules: Vec::new(),
            truncated: false,
            errors: vec![last_error("K32EnumProcessModules")],
        };
    }
    let reported = required_bytes as usize / size_of::<HMODULE>();
    let count = reported.min(handles.len());
    let truncated = reported > handles.len();
    let main = handles.first().copied().unwrap_or(std::ptr::null_mut());
    let mut modules = Vec::with_capacity(count);
    let mut errors = Vec::new();
    let mut seen = HashSet::with_capacity(count);
    for module in handles.into_iter().take(count) {
        let base = module as usize as u64;
        if module.is_null() || !seen.insert(base) {
            continue;
        }
        let mut information: MODULEINFO = unsafe { std::mem::zeroed() };
        if unsafe {
            K32GetModuleInformation(
                process,
                module,
                &mut information,
                size_of::<MODULEINFO>() as u32,
            )
        } == 0
        {
            errors.push(last_error("K32GetModuleInformation"));
            continue;
        }
        let path = module_path(process, module, &mut errors);
        modules.push(ObservedModule {
            base_address: information.lpBaseOfDll as usize as u64,
            image_size: u64::from(information.SizeOfImage),
            path,
            main_image: module == main,
        });
    }
    modules.sort_by_key(|module| module.base_address);
    ModuleEnumeration {
        modules,
        truncated,
        errors,
    }
}

fn capture_virtual_memory(sample: &mut ProcessResourceSample, errors: &mut Vec<CaptureError>) {
    let mut system: SYSTEM_INFO = unsafe { std::mem::zeroed() };
    unsafe { GetSystemInfo(&mut system) };
    let maximum = system.lpMaximumApplicationAddress as usize;
    let mut address = system.lpMinimumApplicationAddress as usize;
    while address <= maximum {
        let mut information: MEMORY_BASIC_INFORMATION = unsafe { std::mem::zeroed() };
        let queried = unsafe {
            VirtualQuery(
                address as *const _,
                &mut information,
                size_of::<MEMORY_BASIC_INFORMATION>(),
            )
        };
        if queried == 0 || information.RegionSize == 0 {
            sample.flags |= process_sample_flag::VIRTUAL_QUERY_DEGRADED;
            errors.push(last_error("VirtualQuery"));
            break;
        }
        let bytes = information.RegionSize as u64;
        if information.State == MEM_RESERVE {
            sample.virtual_reserved_bytes = sample.virtual_reserved_bytes.saturating_add(bytes);
        } else if information.State == MEM_COMMIT {
            sample.virtual_committed_bytes = sample.virtual_committed_bytes.saturating_add(bytes);
            match information.Type {
                MEM_PRIVATE => {
                    sample.virtual_private_bytes =
                        sample.virtual_private_bytes.saturating_add(bytes)
                }
                MEM_MAPPED => {
                    sample.virtual_mapped_bytes = sample.virtual_mapped_bytes.saturating_add(bytes)
                }
                MEM_IMAGE => {
                    sample.virtual_image_bytes = sample.virtual_image_bytes.saturating_add(bytes)
                }
                _ => {}
            }
        }
        let next = (information.BaseAddress as usize).saturating_add(information.RegionSize);
        if next <= address {
            sample.flags |= process_sample_flag::VIRTUAL_QUERY_DEGRADED;
            errors.push(CaptureError::new(0, "VirtualQuery address did not advance"));
            break;
        }
        address = next;
    }
}

fn capture_thread_count(sample: &mut ProcessResourceSample, errors: &mut Vec<CaptureError>) {
    let snapshot = unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0) };
    if snapshot == INVALID_HANDLE_VALUE {
        sample.flags |= process_sample_flag::THREAD_QUERY_DEGRADED;
        errors.push(last_error("CreateToolhelp32Snapshot"));
        return;
    }
    let process_id = unsafe { GetCurrentProcessId() };
    let mut entry: THREADENTRY32 = unsafe { std::mem::zeroed() };
    entry.dwSize = size_of::<THREADENTRY32>() as u32;
    let mut count = 0u64;
    let mut present = unsafe { Thread32First(snapshot, &mut entry) } != 0;
    while present {
        if entry.th32OwnerProcessID == process_id {
            count = count.saturating_add(1);
        }
        present = unsafe { Thread32Next(snapshot, &mut entry) } != 0;
    }
    sample.thread_count = count;
    unsafe { CloseHandle(snapshot) };
}

fn capture_heap_count(sample: &mut ProcessResourceSample, errors: &mut Vec<CaptureError>) {
    let count = unsafe { GetProcessHeaps(0, std::ptr::null_mut()) };
    if count == 0 {
        sample.flags |= process_sample_flag::HEAP_QUERY_DEGRADED;
        errors.push(last_error("GetProcessHeaps"));
    } else {
        sample.heap_count = u64::from(count);
    }
}

fn module_path(
    process: *mut core::ffi::c_void,
    module: HMODULE,
    errors: &mut Vec<CaptureError>,
) -> Option<PathBuf> {
    let mut path = vec![0u16; MODULE_PATH_CAPACITY];
    let length =
        unsafe { K32GetModuleFileNameExW(process, module, path.as_mut_ptr(), path.len() as u32) }
            as usize;
    if length == 0 || length >= path.len() {
        errors.push(last_error("K32GetModuleFileNameExW"));
        return None;
    }
    path.truncate(length);
    Some(PathBuf::from(String::from_utf16_lossy(&path)))
}

fn last_error(operation: &str) -> CaptureError {
    let system_error = unsafe { GetLastError() };
    CaptureError::new(
        system_error,
        format!("{operation} failed with Windows error {system_error}"),
    )
}
