use super::types::AppResult;

pub(crate) fn tokenize_command_line(line: &str) -> AppResult<Vec<String>> {
    let mut tokens = Vec::new();
    let mut current = String::new();
    let mut quote = None;

    for ch in line.chars() {
        match quote {
            Some(delimiter) if ch == delimiter => {
                quote = None;
            }
            Some(_) => current.push(ch),
            None if ch == '"' || ch == '\'' => {
                quote = Some(ch);
            }
            None if ch.is_whitespace() => {
                if !current.is_empty() {
                    tokens.push(std::mem::take(&mut current));
                }
            }
            None => current.push(ch),
        }
    }

    if let Some(delimiter) = quote {
        return Err(format!("unterminated quote: {}", delimiter));
    }
    if !current.is_empty() {
        tokens.push(current);
    }
    Ok(tokens)
}
