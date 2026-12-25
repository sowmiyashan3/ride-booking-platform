import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";

// build goes to ../web/react for the C++ server, dev server on :5173 forwards API calls to :8080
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
