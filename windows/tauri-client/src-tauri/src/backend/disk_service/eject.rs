//! 通过系统 PnP 把某个 target 对应的磁盘设备安全弹出。
//!
//! 走 `CM_Request_Device_Eject`：同步返回 CONFIGRET，拒绝时带 veto 类型和名称。
//! 这条路径与任务栏“安全删除硬件”相同，不经过内核控制通道。

const CR_SUCCESS: u32 = 0;
const CR_REMOVE_VETOED: u32 = 0x17;
const CR_NO_SUCH_DEVNODE: u32 = 0x0D;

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

#[link(name = "cfgmgr32")]
unsafe extern "system" {
    fn CM_Get_Device_ID_List_SizeW(len: *mut u32, filter: *const u16, flags: u32) -> u32;
    fn CM_Get_Device_ID_ListW(filter: *const u16, buffer: *mut u16, len: u32, flags: u32) -> u32;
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

/// 从设备实例 ID 里取 target：`SCSI\DISK&VEN_...\1&2afd7d61&19&000000`
/// 最后一段按 `&` 拆开，第三项是 target，第四项是 LUN。
fn target_from_instance_id(instance_id: &str) -> Option<u32> {
    let last = instance_id.rsplit('\\').next()?;
    let mut parts = last.split('&');
    let _adapter = parts.next()?;
    let _controller = parts.next()?;
    let target = parts.next()?;
    target.parse::<u32>().ok()
}

fn enumerate_yume_disk_instances() -> Vec<String> {
    let filter = wide("SCSI\\DISK&VEN_ZIGHTCH&PROD_YUMEDISK\\");
    let mut char_count = 0u32;
    // SAFETY: strings and out-parameter are valid for the duration of the call.
    if unsafe { CM_Get_Device_ID_List_SizeW(&mut char_count, filter.as_ptr(), 0) } != CR_SUCCESS
        || char_count == 0
    {
        return Vec::new();
    }

    let mut buffer = vec![0u16; char_count as usize];
    // SAFETY: buffer length matches the size returned by the previous call.
    if unsafe {
        CM_Get_Device_ID_ListW(
            filter.as_ptr(),
            buffer.as_mut_ptr(),
            char_count,
            0,
        )
    } != CR_SUCCESS
    {
        return Vec::new();
    }

    let mut result = Vec::new();
    let mut index = 0usize;
    while index < buffer.len() && buffer[index] != 0 {
        let start = index;
        while index < buffer.len() && buffer[index] != 0 {
            index += 1;
        }
        if let Ok(text) = String::from_utf16(&buffer[start..index]) {
            result.push(text);
        }
        index += 1;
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
    let instance = enumerate_yume_disk_instances()
        .into_iter()
        .find(|id| target_from_instance_id(id) == Some(target_id));
    let Some(instance) = instance else {
        return EjectOutcome::NotFound;
    };

    let instance_wide = wide(&instance);
    let mut dev_node = 0u32;
    // SAFETY: instance string is NUL-terminated and valid.
    let locate = unsafe { CM_Locate_DevNodeW(&mut dev_node, instance_wide.as_ptr(), 0) };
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
        CM_Request_Device_EjectW(
            dev_node,
            &mut veto,
            name.as_mut_ptr(),
            name.len() as u32,
            0,
        )
    };

    match result {
        CR_SUCCESS => EjectOutcome::Removed,
        CR_REMOVE_VETOED => {
            let end = name.iter().position(|&c| c == 0).unwrap_or(name.len());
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
    enumerate_yume_disk_instances()
        .iter()
        .any(|id| target_from_instance_id(id) == Some(target_id))
}
