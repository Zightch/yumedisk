use crate::api_error::ApiError;
use network_core::ServerUrl;
use network_core::ServerUrlParseError;

pub fn validate_server_url(server_url: &str) -> Result<ServerUrl, ApiError> {
    ServerUrl::parse(server_url).map_err(|error| {
        let detail = match error {
            ServerUrlParseError::PathNotAllowed => "server-url-extension-not-allowed".to_string(),
            other => other.to_string(),
        };
        ApiError::new(
            "network-server-url-invalid",
            "服务器 URL 无效",
            Some(detail),
        )
    })
}

pub fn validate_disk_name(disk_name: &str) -> Result<&str, ApiError> {
    let disk_name = disk_name.trim();
    if disk_name.is_empty() {
        return Err(ApiError::new("invalid-disk-name", "磁盘名称不能为空", None));
    }

    Ok(disk_name)
}

pub fn draft_not_found_error(draft_id: &str) -> ApiError {
    ApiError::new(
        "network-draft-not-found",
        "网络盘草稿不存在",
        Some(draft_id.to_string()),
    )
}

pub fn draft_item_not_found_error(remote_disk_id: &str) -> ApiError {
    ApiError::new(
        "network-draft-item-not-found",
        "网络盘草稿项不存在",
        Some(remote_disk_id.to_string()),
    )
}

pub fn disk_not_found_error(local_disk_id: &str) -> ApiError {
    ApiError::new(
        "disk-not-found",
        "磁盘不存在",
        Some(local_disk_id.to_string()),
    )
}

#[cfg(test)]
mod tests {
    use super::validate_disk_name;
    use super::validate_server_url;

    #[test]
    fn validate_server_url_rejects_blank_input() {
        let error = validate_server_url("   ").expect_err("blank server addr should fail");
        assert_eq!(error.code, "network-server-url-invalid");

        let error =
            validate_server_url("zydn://127.0.0.1:9736/path").expect_err("URL path should fail");
        assert_eq!(
            error.detail.as_deref(),
            Some("server-url-extension-not-allowed")
        );
    }

    #[test]
    fn validate_disk_name_trims_and_accepts_non_empty_input() {
        let disk_name = validate_disk_name("  disk-a  ").expect("disk name should pass");
        assert_eq!(disk_name, "disk-a");
    }
}
