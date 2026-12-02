import { defineConfig } from "vite";

// Fixed ports (README "Run the dashboard"): Vite 5180, bridge WebSocket 8790. Never 8765.
export default defineConfig({
  server: { host: "127.0.0.1", port: 5180, strictPort: true },
  preview: { host: "127.0.0.1", port: 5181, strictPort: true },
});
