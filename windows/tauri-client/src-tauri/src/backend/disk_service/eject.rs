//! 通过系统 PnP 把某个 target 对应的磁盘设备安全弹出。
//!
//! 走 `CM_Request_Device_Eject`：同步返回 CONFIGRET，拒绝时带 veto 类型和名称。
//! target 到磁盘设备的映射用 `IOCTL_SCSI_GET_ADDRESS` + 产品名确认，不解析设备
//! 实例 ID（实例 ID 里的数字不是 SCSI target）。

use std::ffi::c_void;

const CR_SUCCESS: u32 = 0;
const CR_REMOVE_VETOED: u32 = 0x17;
const CR_NO_SUCH_DEVNODE: u32 = 0x0D;

const DIGCF_PRESENT: u32 = 0x02;
const DIGCF_DEVICEINTERFACE: u32 = 0x10;

const IOCTL_SCSI_GET_ADDRESS: u32 = 0x0004_1010;
const IOCTL_STORAGE_QUERY_PROPERTY: u32 = 0x002D_1400;

const FILE_SHARE_READ: u32 = 0x01;
const FILE_SHARE_WRITE: u32 = 0x02;
const OPEN_EXISTING: u32 = 3;
const INVALID_HANDLE_VALUE: isize = -1;

const PNP_VETO_NAMES: &[(i32, &str)] = &[
    (0, "未知原因"),
    (1, "旧式设备"),
    (2, "正在关闭文件"),
    (3, "应用程序占用"),
    (4, "服务占用"),
    (5, "文件句柄未关闭"),
    (6, "设备正在使用"),
    (7, "驱动拒绝"),
    (8, "设备请求不合法"),
    (9, "电源不足"),
    (10, "设备不可禁用"),
    (11, "旧式驱动"),
    (12, "权限不足"),
    (13, "设备已移除"),
];

#[repr(C)]
struct SpDeviceInterfaceData {
    cb_size: u32,
    interface_class_guid: [u8; 16],
    flags: u32,
    reserved: usize,
}

#[repr(C)]
struct SpDevinfoData {
    cb_size: u32,
    class_guid: [u8; 16],
    dev_inst: u32,
    reserved: usize,
}

#[repr(C)]
struct ScsiAddress {
    length: u32,
    port_number: u8,
    path_id: u8,
    target_id: u8,
    lun: u8,
}

#[repr(C)]
struct StoragePropertyQuery {
    property_id: u32,
    query_type: u32,
}

#[link(name = "setupapi")]
unsafe extern "system" {
    fn SetupDiGetClassDevsW(
        class_guid: *const [u8; 16],
        enumerator: *const u16,
        hwnd_parent: *mut c_void,
        flags: u32,
    ) -> *mut c_void;
    fn SetupDiEnumDeviceInterfaces(
        device_info_set: *mut c_void,
        device_info_data: *mut c_void,
        interface_class_guid: *const [u8; 16],
        member_index: u32,
        device_interface_data: *mut SpDeviceInterfaceData,
    ) -> i32;
    fn SetupDiGetDeviceInterfaceDetailW(
        device_info_set: *mut c_void,
        device_interface_data: *mut SpDeviceInterfaceData,
        device_interface_detail_data: *mut c_void,
        device_interface_detail_data_size: u32,
        required_size: *mut u32,
        device_info_data: *mut SpDevinfoData,
    ) -> i32;
    fn SetupDiGetDeviceInstanceIdW(
        device_info_set: *mut c_void,
        device_info_data: *mut SpDevinfoData,
        device_instance_id: *mut u16,
        device_instance_id_size: u32,
        required_size: *mut u32,
    ) -> i32;
    fn SetupDiDestroyDeviceInfoList(device_info_set: *mut c_void) -> i32;
}

#[link(name = "kernel32")]
unsafe extern "system" {
    fn CreateFileW(
        file_name: *const u16,
        desired_access: u32,
        share_mode: u32,
        security_attributes: *mut c_void,
        creation_disposition: u32,
        flags_and_attributes: u32,
        template_file: *mut c_void,
    ) -> isize;
    fn DeviceIoControl(
        device: isize,
        io_control_code: u32,
        in_buffer: *mut c_void,
        in_buffer_size: u32,
        out_buffer: *mut c_void,
        out_buffer_size: u32,
        bytes_returned: *mut u32,
        overlapped: *mut c_void,
    ) -> i32;
    fn CloseHandle(object: isize) -> i32;
}

#[link(name = "cfgmgr32")]
unsafe extern "system" {
    fn CM_Locate_DevNodeW(node: *mut u32, device_id: *const u16, flags: u32) -> u32;
    fn CM_Request_Device_EjectW(
        node: u32,
        veto_type: *mut i32,
        veto_name: *mut u16,
        name_len: u32,
        flags: u32,
    ) -> u32;
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

/// `{53f56307-b6bf-11d0-94f2-00a0c91efb8b}` 的字节序 GUID。
const DISK_DEVICE_INTERFACE_GUID: [u8; 16] = [
    0x07, 0x63, 0xf5, 0x53, 0xbf, 0xb6, 0xd0, 0x11, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b,
];

struct DiskInterface {
    instance_id: String,
    target_id: u8,
    lun: u8,
}

unsafe fn open_device(path_wide: &[u16]) -> isize {
    // SAFETY: path is NUL-terminated.
    unsafe {
        CreateFileW(
            path_wide.as_ptr(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            std::ptr::null_mut(),
            OPEN_EXISTING,
            0,
            std::ptr::null_mut(),
        )
    }
}

unsafe fn query_scsi_address(path_wide: &[u16]) -> Option<ScsiAddress> {
    // SAFETY: see open_device.
    let handle = unsafe { open_device(path_wide) };
    if handle == INVALID_HANDLE_VALUE || handle == 0 {
        return None;
    }

    let mut address = ScsiAddress {
        length: std::mem::size_of::<ScsiAddress>() as u32,
        port_number: 0,
        path_id: 0,
        target_id: 0,
        lun: 0,
    };
    let mut returned = 0u32;
    // SAFETY: buffers match the sizes passed to DeviceIoControl.
    let ok = unsafe {
        DeviceIoControl(
            handle,
            IOCTL_SCSI_GET_ADDRESS,
            std::ptr::null_mut(),
            0,
            &mut address as *mut _ as *mut c_void,
            std::mem::size_of::<ScsiAddress>() as u32,
            &mut returned,
            std::ptr::null_mut(),
        )
    };
    // SAFETY: handle came from CreateFileW.
    unsafe { CloseHandle(handle) };
    if ok == 0 {
        return None;
    }
    Some(address)
}

unsafe fn is_yume_disk(path_wide: &[u16]) -> bool {
    // SAFETY: see open_device.
    let handle = unsafe { open_device(path_wide) };
    if handle == INVALID_HANDLE_VALUE || handle == 0 {
        return false;
    }

    let query = StoragePropertyQuery {
        property_id: 0,
        query_type: 0,
    };
    let mut buffer = [0u8; 1024];
    let mut returned = 0u32;
    // SAFETY: buffers match the sizes passed to DeviceIoControl.
    let ok = unsafe {
        DeviceIoControl(
            handle,
            IOCTL_STORAGE_QUERY_PROPERTY,
            &query as *const _ as *mut c_void,
            std::mem::size_of::<StoragePropertyQuery>() as u32,
            buffer.as_mut_ptr() as *mut c_void,
            buffer.len() as u32,
            &mut returned,
            std::ptr::null_mut(),
        )
    };
    // SAFETY: handle came from CreateFileW.
    unsafe { CloseHandle(handle) };
    if ok == 0 || returned < 20 {
        return false;
    }

    let vendor_offset = u32::from_le_bytes([buffer[12], buffer[13], buffer[14], buffer[15]]) as usize;
    let product_offset = u32::from_le_bytes([buffer[16], buffer[17], buffer[18], buffer[19]]) as usize;
    let read_cstr = |offset: usize| -> String {
        if offset == 0 || offset >= buffer.len() {
            return String::new();
        }
        let end = buffer[offset..]
            .iter()
            .position(|&byte| byte == 0)
            .map(|pos| offset + pos)
            .unwrap_or(buffer.len());
        String::from_utf8_lossy(&buffer[offset..end]).trim().to_string()
    };

    let vendor = read_cstr(vendor_offset);
    let product = read_cstr(product_offset);
    vendor.eq_ignore_ascii_case("Zightch") || product.to_ascii_lowercase().contains("yumedisk")
}

fn enumerate_yume_disks() -> Vec<DiskInterface> {
    let mut result = Vec::new();
    // SAFETY: all pointers are valid for the duration of each call; the info set
    // is destroyed before returning.
    unsafe {
        let info_set = SetupDiGetClassDevsW(
            &DISK_DEVICE_INTERFACE_GUID,
            std::ptr::null(),
            std::ptr::null_mut(),
            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE,
        );
        if info_set == usize::MAX as *mut c_void || info_set.is_null() {
            return result;
        }

        let mut index = 0u32;
        loop {
            let mut interface_data = SpDeviceInterfaceData {
                cb_size: std::mem::size_of::<SpDeviceInterfaceData>() as u32,
                interface_class_guid: [0u8; 16],
                flags: 0,
                reserved: 0,
            };
            if SetupDiEnumDeviceInterfaces(
                info_set,
                std::ptr::null_mut(),
                &DISK_DEVICE_INTERFACE_GUID,
                index,
                &mut interface_data,
            ) == 0
            {
                break;
            }
            index += 1;

            let mut required = 0u32;
            let mut devinfo = SpDevinfoData {
                cb_size: std::mem::size_of::<SpDevinfoData>() as u32,
                class_guid: [0u8; 16],
                dev_inst: 0,
                reserved: 0,
            };
            let _ = SetupDiGetDeviceInterfaceDetailW(
                info_set,
                &mut interface_data,
                std::ptr::null_mut(),
                0,
                &mut required,
                &mut devinfo,
            );
            if required == 0 {
                continue;
            }

            let mut detail = vec![0u8; required as usize];
            // cbSize of SP_DEVICE_INTERFACE_DETAIL_DATA: 8 on x64, 6 on x86.
            let detail_cb = if std::mem::size_of::<usize>() == 8 { 8u32 } else { 6u32 };
            detail[0..4].copy_from_slice(&detail_cb.to_le_bytes());
            if SetupDiGetDeviceInterfaceDetailW(
                info_set,
                &mut interface_data,
                detail.as_mut_ptr() as *mut c_void,
                required,
                &mut required,
                &mut devinfo,
            ) == 0
            {
                continue;
            }

            let mut path_z = detail[4..]
                .chunks_exact(2)
                .map(|pair| u16::from_le_bytes([pair[0], pair[1]]))
                .take_while(|&unit| unit != 0)
                .collect::<Vec<u16>>();
            path_z.push(0);

            if !is_yume_disk(&path_z) {
                continue;
            }
            let Some(address) = query_scsi_address(&path_z) else {
                continue;
            };

            let mut instance = vec![0u16; 256];
            if SetupDiGetDeviceInstanceIdW(
                info_set,
                &mut devinfo,
                instance.as_mut_ptr(),
                instance.len() as u32,
                std::ptr::null_mut(),
            ) == 0
            {
                continue;
            }
            let end = instance.iter().position(|&unit| unit == 0).unwrap_or(0);
            result.push(DiskInterface {
                instance_id: String::from_utf16_lossy(&instance[..end]),
                target_id: address.target_id,
                lun: address.lun,
            });
        }

        SetupDiDestroyDeviceInfoList(info_set);
    }
    result
}

#[allow(dead_code)]
pub enum EjectOutcome {
    Removed,
    Rejected { veto: i32, veto_name: String },
    NotFound,
    Error(u32),
}

pub fn eject_target(target_id: u32) -> EjectOutcome {
    let Some(disk) = enumerate_yume_disks()
        .into_iter()
        .find(|disk| disk.target_id as u32 == target_id && disk.lun == 0)
    else {
        return EjectOutcome::NotFound;
    };

    let instance = wide(&disk.instance_id);
    let mut dev_node = 0u32;
    // SAFETY: instance string is NUL-terminated.
    let locate = unsafe { CM_Locate_DevNodeW(&mut dev_node, instance.as_ptr(), 0) };
    if locate == CR_NO_SUCH_DEVNODE {
        return EjectOutcome::NotFound;
    }
    if locate != CR_SUCCESS {
        return EjectOutcome::Error(locate);
    }

    let mut veto = 0i32;
    let mut name = vec![0u16; 260];
    // SAFETY: out-parameters point at writable buffers of the stated sizes.
    let result = unsafe {
        CM_Request_Device_EjectW(dev_node, &mut veto, name.as_mut_ptr(), name.len() as u32, 0)
    };

    match result {
        CR_SUCCESS => EjectOutcome::Removed,
        CR_REMOVE_VETOED => {
            let end = name.iter().position(|&unit| unit == 0).unwrap_or(name.len());
            EjectOutcome::Rejected {
                veto,
                veto_name: String::from_utf16_lossy(&name[..end]),
            }
        }
        CR_NO_SUCH_DEVNODE => EjectOutcome::NotFound,
        other => EjectOutcome::Error(other),
    }
}

pub fn veto_reason_text(veto: i32) -> &'static str {
    PNP_VETO_NAMES
        .iter()
        .find(|(code, _)| *code == veto)
        .map(|(_, text)| *text)
        .unwrap_or("系统拒绝")
}

/// 目标对应的磁盘设备当前是否存在。用于系统发起弹出后的状态转换。
pub fn is_target_present(target_id: u32) -> bool {
    enumerate_yume_disks()
        .iter()
        .any(|disk| disk.target_id as u32 == target_id && disk.lun == 0)
}
