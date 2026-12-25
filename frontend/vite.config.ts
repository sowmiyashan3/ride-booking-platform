import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";

// `npm run build` writes the app into ../web/react, where the C++ server serves it
// (open http://localhost:8080/app). `npm run dev` runs Vite's dev server on :5173 with
// hot reload and forwards API and WebSocket calls to the C++ server on :8080.
export default defineConfig({
  plugins: [react()],
  base: "/react/",
  build: { outDir: "../web/react", emptyOutDir: true },
  server: {
    proxy: {
      "/v1": "http://localhost:8080",
      "/ws": { target: "ws://localhost:8080", ws: true },
    },
  },
});
