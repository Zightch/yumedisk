package config

import (
	"bufio"
	"fmt"
	"os"
	"strconv"
	"strings"
)

func loadKeyValues(path string) (map[string]string, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}

	values, err := parseTOML(string(data))
	if err != nil {
		return nil, fmt.Errorf("parse %s: %w", path, err)
	}
	return values, nil
}

func parseTOML(content string) (map[string]string, error) {
	values := make(map[string]string)
	scanner := bufio.NewScanner(strings.NewReader(content))
	lineNo := 0
	section := ""

	for scanner.Scan() {
		lineNo++
		line := strings.TrimSpace(stripInlineComment(scanner.Text()))
		if line == "" {
			continue
		}

		if strings.HasPrefix(line, "[") {
			if !strings.HasSuffix(line, "]") {
				return nil, fmt.Errorf("line %d: invalid section header", lineNo)
			}
			section = strings.TrimSpace(line[1 : len(line)-1])
			if section == "" || strings.Contains(section, ".") {
				return nil, fmt.Errorf("line %d: invalid section name", lineNo)
			}
			continue
		}

		key, raw, ok := strings.Cut(line, "=")
		if !ok {
			return nil, fmt.Errorf("line %d: missing '='", lineNo)
		}
		key = strings.TrimSpace(key)
		raw = strings.TrimSpace(raw)
		if key == "" {
			return nil, fmt.Errorf("line %d: empty key", lineNo)
		}
		if strings.HasPrefix(raw, "[") {
			startLine := lineNo
			for !arrayValueComplete(raw) {
				if !scanner.Scan() {
					return nil, fmt.Errorf("line %d: unterminated array", startLine)
				}
				lineNo++
				raw += "\n" + strings.TrimSpace(stripInlineComment(scanner.Text()))
			}
		}

		fullKey := key
		if section != "" {
			fullKey = section + "." + key
		}
		values[fullKey] = raw
	}
	if err := scanner.Err(); err != nil {
		return nil, err
	}
	return values, nil
}

func stripInlineComment(line string) string {
	var builder strings.Builder
	inQuotes := false
	escaped := false

	for _, r := range line {
		switch {
		case escaped:
			builder.WriteRune(r)
			escaped = false
		case r == '\\' && inQuotes:
			builder.WriteRune(r)
			escaped = true
		case r == '"':
			builder.WriteRune(r)
			inQuotes = !inQuotes
		case r == '#' && !inQuotes:
			return builder.String()
		default:
			builder.WriteRune(r)
		}
	}
	return builder.String()
}

func getString(values map[string]string, key, fallback string) string {
	raw, ok := values[key]
	if !ok {
		return fallback
	}
	if unquoted, err := strconv.Unquote(raw); err == nil {
		return unquoted
	}
	return strings.TrimSpace(strings.Trim(raw, `"`))
}

func getUint64(values map[string]string, key string) (uint64, bool, error) {
	raw, ok := values[key]
	if !ok {
		return 0, false, nil
	}
	value, err := strconv.ParseUint(strings.TrimSpace(raw), 10, 64)
	if err != nil {
		return 0, false, fmt.Errorf("invalid %s: %w", key, err)
	}
	return value, true, nil
}

func getBool(values map[string]string, key string) (bool, bool, error) {
	raw, ok := values[key]
	if !ok {
		return false, false, nil
	}
	value, err := strconv.ParseBool(strings.TrimSpace(raw))
	if err != nil {
		return false, false, fmt.Errorf("invalid %s: %w", key, err)
	}
	return value, true, nil
}

func getStringArray(values map[string]string, key string) ([]string, bool, error) {
	raw, ok := values[key]
	if !ok {
		return nil, false, nil
	}
	raw = strings.TrimSpace(raw)
	if len(raw) < 2 || raw[0] != '[' || raw[len(raw)-1] != ']' {
		return nil, false, fmt.Errorf("invalid %s: expected string array", key)
	}
	body := strings.TrimSpace(raw[1 : len(raw)-1])
	if body == "" {
		return []string{}, true, nil
	}

	var items []string
	for len(body) > 0 {
		body = strings.TrimSpace(body)
		if body == "" || body[0] != '"' {
			return nil, false, fmt.Errorf("invalid %s: expected quoted string", key)
		}
		end, escaped := -1, false
		for index := 1; index < len(body); index++ {
			switch {
			case escaped:
				escaped = false
			case body[index] == '\\':
				escaped = true
			case body[index] == '"':
				end = index
				index = len(body)
			}
		}
		if end < 0 {
			return nil, false, fmt.Errorf("invalid %s: unterminated string", key)
		}
		item, err := strconv.Unquote(body[:end+1])
		if err != nil {
			return nil, false, fmt.Errorf("invalid %s: %w", key, err)
		}
		items = append(items, item)
		body = strings.TrimSpace(body[end+1:])
		if body == "" {
			break
		}
		if body[0] != ',' {
			return nil, false, fmt.Errorf("invalid %s: expected comma", key)
		}
		body = strings.TrimSpace(body[1:])
		if body == "" {
			break
		}
	}
	return items, true, nil
}

func arrayValueComplete(raw string) bool {
	inQuotes, escaped := false, false
	depth := 0
	for _, char := range raw {
		switch {
		case escaped:
			escaped = false
		case char == '\\' && inQuotes:
			escaped = true
		case char == '"':
			inQuotes = !inQuotes
		case !inQuotes && char == '[':
			depth++
		case !inQuotes && char == ']':
			depth--
		}
	}
	return !inQuotes && depth == 0
}
