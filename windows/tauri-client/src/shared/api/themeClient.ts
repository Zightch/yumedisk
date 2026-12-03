import { invoke } from "@tauri-apps/api/core";
import {
  THEME_COLORS,
  THEME_MODES,
  type AppTheme,
  type ThemeColor,
  type ThemeMode,
} from "../theme/theme";

function isThemeMode(value: unknown): value is ThemeMode {
  return typeof value === "string" && THEME_MODES.some((mode) => mode === value);
}

function isThemeColor(value: unknown): value is ThemeColor {
  return typeof value === "string" && THEME_COLORS.some((color) => color === value);
}

function isAppTheme(value: unknown): value is AppTheme {
  if (!value || typeof value !== "object") {
    return false;
  }

  return (
    isThemeMode(Reflect.get(value, "mode")) && isThemeColor(Reflect.get(value, "color"))
  );
}

export async function loadClientTheme(): Promise<AppTheme | null> {
  const theme = await invoke<AppTheme | null>("load_client_theme");
  return isAppTheme(theme) ? theme : null;
}

export async function saveClientTheme(theme: AppTheme): Promise<void> {
  await invoke<void>("save_client_theme", {
    mode: theme.mode,
    color: theme.color,
  });
}
