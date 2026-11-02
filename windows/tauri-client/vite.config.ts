import { mkdirSync } from "node:fs";
import { resolve } from "node:path";
import { defineConfig } from "vite";
import vue from "@vitejs/plugin-vue";

// Some Windows developer machines deny deleting files under %TEMP% (esbuild
// writes its transform temp files there and removes them right away), which
// fails `vite build` with "Access is denied". Keep esbuild's temp files inside
// the project so a plain `pnpm build` / `pnpm tauri build` works without
// touching environment variables or permissions.
// @ts-expect-error process is a nodejs global
if (process.platform === "win32") {
  // @ts-expect-error process is a nodejs global
  const tempDir = resolve(process.cwd(), "node_modules", ".cache", "yd-temp");
  mkdirSync(tempDir, { recursive: true });
  // @ts-expect-error process is a nodejs global
  process.env.TMP = tempDir;
  // @ts-expect-error process is a nodejs global
  process.env.TEMP = tempDir;
}

// @ts-expect-error process is a nodejs global
const host = process.env.TAURI_DEV_HOST;

// https://vite.dev/config/
export default defineConfig(async () => ({
  plugins: [vue()],

  // Vite options tailored for Tauri development and only applied in `tauri dev` or `tauri build`
  //
  // 1. prevent Vite from obscuring rust errors
  clearScreen: false,
  // 2. tauri expects a fixed port, fail if that port is not available
  server: {
    port: 1420,
    strictPort: true,
    host: host || false,
    hmr: host
      ? {
          protocol: "ws",
          host,
          port: 1421,
        }
      : undefined,
    watch: {
      // 3. tell Vite to ignore watching `src-tauri`
      ignored: ["**/src-tauri/**"],
    },
  },
}));
