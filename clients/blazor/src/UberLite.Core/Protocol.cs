using System.Buffers.Binary;
using System.Text.Json;

namespace UberLite.Core;

// /ws/driver protocol: 32-byte binary pings, JSON for the rare commands
public static class Protocol
{
    public const int PingSize = 32;

    // 32-byte GPS frame: u64 seq, f64 lat, f64 lng, i64 ts_ms, always little-endian (server uses memcpy)
    public static byte[] EncodePing(ulong seq, double lat, double lng, long timestampMs)
    {
        var frame = new byte[PingSize];
        WritePing(frame, seq, lat, lng, timestampMs);
        return frame;
    }

    public static void WritePing(Span<byte> frame, ulong seq, double lat, double lng, long timestampMs)
    {
        if (frame.Length < PingSize) throw new ArgumentException("frame must be at least 32 bytes", nameof(frame));
        BinaryPrimitives.WriteUInt64LittleEndian(frame[0..8], seq);
        BinaryPrimitives.WriteDoubleLittleEndian(frame[8..16], lat);
        BinaryPrimitives.WriteDoubleLittleEndian(frame[16..24], lng);
        BinaryPrimitives.WriteInt64LittleEndian(frame[24..32], timestampMs);
    }

    // reads a frame back, used by the tests
    public static (ulong Seq, double Lat, double Lng, long TimestampMs) DecodePing(ReadOnlySpan<byte> frame)
    {
        if (frame.Length != PingSize) throw new ArgumentException($"a ping is exactly {PingSize} bytes", nameof(frame));
        return (BinaryPrimitives.ReadUInt64LittleEndian(frame[0..8]),
                BinaryPrimitives.ReadDoubleLittleEndian(frame[8..16]),
                BinaryPrimitives.ReadDoubleLittleEndian(frame[16..24]),
                BinaryPrimitives.ReadInt64LittleEndian(frame[24..32]));
    }

    // driver command JSON: accept, decline, arrived, start, end, cancel
    public static string Command(string type, long tripId) =>
        JsonSerializer.Serialize(new { type, trip_id = tripId });

    public static class Commands
    {
        public const string Accept = "accept";
        public const string Decline = "decline";
        public const string Arrived = "arrived";
        public const string Start = "start";
        public const string End = "end";
        public const string Cancel = "cancel";
    }
}
