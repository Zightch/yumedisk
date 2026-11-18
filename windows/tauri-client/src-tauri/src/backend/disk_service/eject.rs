//! 通过系统 PnP 把某个 target 对应的磁盘设备安全弹出。
//!
//! 走 `CM_Request_Device_Eject`：同步返回 CONFIGRET，拒绝时带 veto 类型和名称。
//! target 到磁盘设备的映射直接读磁盘设备实例 ID 的最后一段地址
//! （`...\<instance>&<path><target><lun>`，十六进制）：不用打开设备句柄，非管理员
//! 也能用。之前用 `IOCTL_SCSI_GET_ADDRESS` 需要读权限，非提权时拿不到地址，
//! 映射失败被当成“设备已消失”，拔出会绕过系统的占用检查直接强拆。

use std::ffi::c_void;

const CR_SUCCESS: u32 = 0;
const CR_REMOVE_VETOED: u32 = 0x17;
const CR_NO_SUCH_DEVNODE: u32 = 0x0D;

const DIGCF_PRESENT: u32 = 0x02;
const DIGCF_DEVICEINTERFACE: u32 = 0x10;

const DISK_VENDOR_TAG: &str = "VEN_ZIGHTCH";
const DISK_PRODUCT_TAG: &str = "PROD_YUMEDISK";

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
}

/// 从磁盘设备实例 ID 解析 SCSI 地址。StorPort 给子设备的实例 ID 形如
/// `SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\1&2afd7d61&19&000100`，最后一段的
/// 最后 6 位十六进制是 `path target lun`。
fn parse_target_lun(instance_id: &str) -> Option<(u8, u8)> {
    let upper = instance_id.to_ascii_uppercase();
    if !upper.contains(DISK_VENDOR_TAG) || !upper.contains(DISK_PRODUCT_TAG) {
        return None;
    }

    let address = instance_id.rsplit('\\').next()?.rsplit('&').next()?;
    if address.len() != 6 || !address.chars().all(|ch| ch.is_ascii_hexdigit()) {
        return None;
    }

    let path = u8::from_str_radix(&address[0..2], 16).ok()?;
    let target = u8::from_str_radix(&address[2..4], 16).ok()?;
    let lun = u8::from_str_radix(&address[4..6], 16).ok()?;
    if path != 0 {
        return None;
    }

    Some((target, lun))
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
            let instance_id = String::from_utf16_lossy(&instance[..end]);
            let Some((target, lun)) = parse_target_lun(&instance_id) else {
                continue;
            };
            if lun != 0 {
                continue;
            }
            result.push(DiskInterface {
                instance_id,
                target_id: target,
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
        .find(|disk| disk.target_id as u32 == target_id)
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

#[cfg(test)]
mod tests {
    use super::parse_target_lun;

    #[test]
    fn parses_target_and_lun_from_disk_instance_id() {
        let id = r"SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\1&2AFD7D61&19&000000";
        assert_eq!(parse_target_lun(id), Some((0, 0)));

        let id = r"SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\1&2AFD7D61&19&000100";
        assert_eq!(parse_target_lun(id), Some((1, 0)));

        let id = r"SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\1&2AFD7D61&19&000203";
        assert_eq!(parse_target_lun(id), Some((2, 3)));
    }

    #[test]
    fn rejects_other_disks_and_bad_addresses() {
        let other = r"SCSI\DISK&VEN_NVME&PROD_VMWARE_VIRTUAL_N\5&25A13950&0&000000";
        assert_eq!(parse_target_lun(other), None);

        let short = r"SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\1&2AFD7D61&19&0100";
        assert_eq!(parse_target_lun(short), None);

        let non_zero_path =
            r"SCSI\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\1&2AFD7D61&19&010000";
        assert_eq!(parse_target_lun(non_zero_path), None);
    }
}
