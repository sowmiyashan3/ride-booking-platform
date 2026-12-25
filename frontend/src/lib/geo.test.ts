import { describe, expect, it } from "vitest";
import { distance, encodePing, fmt, PathMover, type LatLng } from "./geo";

describe("distance", () => {
  it("matches a known distance", () => {
    // downtown Dallas -> Love Field: about 9 km as the crow flies
    expect(distance([32.7767, -96.797], [32.8471, -96.8518]) / 1000).toBeCloseTo(9, 0);
  });
  it("is zero for the same point", () => {
    expect(distance([52.09, 5.12], [52.09, 5.12])).toBe(0);
  });
});

describe("PathMover", () => {
  const line: LatLng[] = [
    [52.0, 5.0],
    [52.001, 5.0], // ~111 m north
    [52.001, 5.002], // then ~137 m east
  ];
  it("follows every point of the route at the given speed", () => {
    const m = new PathMover(line, 50);
    m.step(1);
    expect(m.i).toBe(1);
    expect(distance(m.pos, line[0])).toBeCloseTo(50, 0);
    m.step(2); // 150 m total: past the corner
    expect(m.i).toBe(2);
    expect(m.pos[0]).toBeCloseTo(52.001, 6);
    expect(m.done).toBe(false);
    m.step(10);
    expect(m.done).toBe(true);
    expect(m.pos).toEqual(line[2]);
    expect(m.remaining()).toBe(0);
  });
  it("counts the distance still to drive", () => {
    const m = new PathMover(line, 10);
    const total = distance(line[0], line[1]) + distance(line[1], line[2]);
    expect(m.remaining()).toBeCloseTo(total, 3);
  });
});

describe("encodePing", () => {
  it("builds the 32-byte little-endian frame the server parses", () => {
    const v = new DataView(encodePing(7, [32.78, -96.8], 1_700_000_000_123));
    expect(v.byteLength).toBe(32);
    expect(v.getBigUint64(0, true)).toBe(7n);
    expect(v.getFloat64(8, true)).toBe(32.78);
    expect(v.getFloat64(16, true)).toBe(-96.8);
    expect(v.getBigInt64(24, true)).toBe(1_700_000_000_123n);
  });
});

describe("fmt", () => {
  it("formats money in cents and rounds minutes up to at least 1", () => {
    expect(fmt.money(750)).toBe("$7.50");
    expect(fmt.min(10)).toBe(1);
    expect(fmt.min(150)).toBe(3);
    expect(fmt.km(2200)).toBe("2.2 km");
  });
});
