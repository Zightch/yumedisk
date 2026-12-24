import { ref } from "vue";
import { loadClientTheme, saveClientTheme } from "../../shared/api/themeClient";
import { DEFAULT_THEME, applyTheme, type AppTheme } from "../../shared/theme/theme";

export function useClientTheme() {
  const clientTheme = ref<AppTheme>({ ...DEFAULT_THEME });

  async function restoreClientTheme(): Promise<void> {
    try {
      const theme = await loadClientTheme();
      if (theme !== null) {
        clientTheme.value = theme;
        applyTheme(theme);
      }
    } catch {
      // Theme persistence is best effort; keep the default theme when it cannot be read.
    }
  }

  async function changeClientTheme(theme: AppTheme): Promise<void> {
    clientTheme.value = theme;
    applyTheme(theme);
    await saveClientTheme(theme);
  }

  return {
    clientTheme,
    restoreClientTheme,
    changeClientTheme,
  };
}
