// Browser end-to-end test: a rider (one browser tab) books a ride, a driver (another tab)
// accepts, drives the road route to the pickup and the destination, and ends it.
// The pickup/destination points are in Utrecht (data/roads-utrecht.bin); change them for Dallas.
// End-to-end: a real browser rider books a ride, a real browser driver takes it.
import puppeteer from "puppeteer-core";
import fs from "fs";
// Usage: (cd tests/browser && npm install puppeteer-core@23) then, with a server running and a road graph loaded:
//   node tests/browser/e2e.mjs        (CHROME=/path/to/chrome, BASE=http://localhost:8080; ROADS_JSON draws an offline basemap)
//   APP=react node tests/browser/e2e.mjs   runs the same ride against the React apps (/react/#/rider, /react/#/driver)
const BASE = process.env.BASE || "http://localhost:8080";
const roads = process.env.ROADS_JSON ? JSON.parse(fs.readFileSync(process.env.ROADS_JSON)) : [];
const OUT = process.env.OUT || ".";
const REACT = process.env.APP === "react";
const PAGES = REACT ? { driver: "/react/#/driver", rider: "/react/#/rider" } : { driver: "/driver.html", rider: "/rider.html" };
const browser = await puppeteer.launch({ executablePath: process.env.CHROME || "/usr/bin/google-chrome", headless: "new", args: ["--no-sandbox", "--disable-background-timer-throttling", "--disable-renderer-backgrounding", "--disable-backgrounding-occluded-windows", "--disable-features=CalculateNativeWinOcclusion"], protocolTimeout: 600000 });
const errors = [];
async function open(path) {
  const p = await browser.newPage();
  await p.setViewport({ width: 1280, height: 800 });
  await p.setRequestInterception(true);
  p.on("request", (r) => (/cartocdn|googleapis|gstatic/.test(r.url()) ? r.abort() : r.continue()));  // no internet here
  p.on("pageerror", (e) => errors.push(path + ": " + e.message));
  p.on("console", (m) => m.type() === "error" && !/ERR_FAILED|net::/.test(m.text()) && errors.push(path + ": " + m.text()));
  await p.goto(BASE + path, { waitUntil: "networkidle2" });
  await p.waitForFunction(() => window.ulMap);
  // Test-only base map: the real road network from our road graph (tiles can't load offline).
  await p.evaluate((roads) => { if (!window.L) return; const cv = L.canvas(); for (const r of roads) L.polyline(r, { color: "#c8ced6", weight: 2, interactive: false, renderer: cv }).addTo(ulMap); }, roads);
  return p;
}
const tap = (p, sel) => p.$eval(sel, (e) => e.click());
const click = (p, lat, lng) => p.evaluate((lat, lng) => ulMap.fire("click", { latlng: { lat, lng } }), lat, lng);
const text = (p) => p.$eval("#view", (e) => e.innerText);
const waitText = (p, re, ms = 60000) => p.waitForFunction((src) => new RegExp(src).test(document.querySelector("#view").innerText), { timeout: ms, polling: 1000 }, re.source);
const shot = (p, name) => p.screenshot({ path: `${OUT}/${name}.png` });

let driver, rider;
try {
driver = await open(PAGES.driver);
await driver.type("#did", "0"); await driver.$eval("#did", (e) => (e.value = "501"));
await tap(driver, "#go"); await waitText(driver, /car/);
await click(driver, 52.0905, 5.1365); await waitText(driver, /Ready to drive/);
await driver.evaluate(() => ulMap.setView([52.087, 5.128], 15));
await tap(driver, "#online"); await waitText(driver, /Waiting for a ride/);
console.log("driver online");

rider = await open(PAGES.rider);
await rider.$eval("#rid", (e) => (e.value = "9101"));
await tap(rider, "#go"); await waitText(rider, /Where are you/);
await click(rider, 52.0868, 5.1290); await waitText(rider, /Where to/);
await click(rider, 52.0795, 5.1105); await waitText(rider, /Request ride/);
await shot(rider, "1-rider-price");
console.log("rider price:", (await text(rider)).replace(/\n+/g, " | "));
await tap(rider, "#book"); await waitText(rider, /Finding you a driver|on the way/);

await waitText(driver, /New ride request/); await shot(driver, "2-driver-offer");
console.log("driver offer:", (await text(driver)).replace(/\n+/g, " | "));
await tap(driver, "#accept"); console.log("accepted"); await waitText(driver, /Drive to the pickup/); console.log("driving");
await driver.evaluate(() => document.querySelector('[data-speed="10"]').click());
await waitText(rider, /on the way/); await new Promise((r) => setTimeout(r, 6000));
await shot(rider, "3-rider-car-coming"); await shot(driver, "3-driver-to-pickup");
console.log("rider:", (await text(rider)).replace(/\n+/g, " | "));
await driver.waitForFunction(() => document.querySelector("#arrived") && !document.querySelector("#arrived").disabled, { timeout: 240000, polling: 1000 });
await tap(driver, "#arrived"); await waitText(driver, /At the pickup/);
await waitText(rider, /Your driver is here/); console.log("rider sees: driver is here");
await tap(driver, "#start"); await waitText(driver, /Drive to the destination/);
await driver.evaluate(() => document.querySelector('[data-speed="10"]').click());
await waitText(rider, /On your way/); await new Promise((r) => setTimeout(r, 8000));
await shot(rider, "4-rider-on-ride");
await driver.waitForFunction(() => document.querySelector("#end") && !document.querySelector("#end").disabled, { timeout: 240000, polling: 1000 });
await tap(driver, "#end"); await waitText(driver, /Ride complete/);
await waitText(rider, /arrived/); await shot(rider, "5-rider-done"); await shot(driver, "5-driver-done");
console.log("driver:", (await text(driver)).replace(/\n+/g, " | "));
console.log("rider:", (await text(rider)).replace(/\n+/g, " | "));
console.log("page errors:", errors.length ? errors : "none");
} catch (e) {
  console.log("FAILED:", e.message.split("\n")[0]);
  console.log("page errors:", errors);
  if (driver) console.log("driver state:", JSON.stringify(await driver.evaluate(() => window.ulState())), await driver.$eval("#view", (e) => e.innerHTML.match(/<button id="arrived"[^>]*>/)?.[0]));
  if (driver) console.log("driver screen:", (await text(driver)).replace(/\n+/g, " | "));
  if (rider) console.log("rider screen:", (await text(rider)).replace(/\n+/g, " | "));
}
await browser.close();
