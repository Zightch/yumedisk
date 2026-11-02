use crate::error::CompactError;

/// 所有字节是否相同。空输入返回 `false`。
pub(crate) fn is_solid_byte(input: &[u8]) -> bool {
    let Some(first) = input.first() else {
        return false;
    };
    input.iter().all(|byte| byte == first)
}

/// solid-byte 的 body 只有一个字节。
pub(crate) fn encode(input: &[u8]) -> Result<Vec<u8>, CompactError> {
    if input.is_empty() {
        return Err(CompactError::EmptyInput);
    }
    if !is_solid_byte(input) {
        return Err(CompactError::NotSolidByte);
    }
    Ok(vec![input[0]])
}

/// 把单字节 body 展开成 `expected_len` 字节。
pub(crate) fn decode(body: &[u8], expected_len: usize) -> Result<Vec<u8>, CompactError> {
    if body.len() != 1 {
        return Err(CompactError::TruncatedBody {
            need: 1,
            actual: body.len(),
        });
    }
    Ok(vec![body[0]; expected_len])
}
