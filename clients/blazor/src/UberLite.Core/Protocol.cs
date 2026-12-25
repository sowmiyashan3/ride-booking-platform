using System.Buffers.Binary;
using System.Text.Json;

namespace UberLite.Core;

/// <summary>
/// The wire protocol of /ws/driver, the same one the phones, the simulator and the JS/React apps use.
/// Pings are 32 binary bytes (99% of all traffic); rare control messages are JSON.
/// </summary>
public static class Protocol
{
    public const int PingSize = 32;

    /// <summary>
    /// Builds the 32-byte GPS frame: u64 seq | f64 lat | f64 lng | i64 ts_ms, little-endian.
    /// The server reads it with memcpy on x86, so the byte order must be little-endian
    /// whatever machine this runs on; BinaryPrimitives makes that explicit.
    /// </summary>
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

    /// <summary>Reads a frame back. Used by the tests (and handy for debugging captures).</summary>
    public static (ulong Seq, double Lat, double Lng, long TimestampMs) DecodePing(ReadOnlySpan<byte> frame)
    {
        if (frame.Length != PingSize) throw new ArgumentException($"a ping is exactly {PingSize} bytes", nameof(frame));
        return (BinaryPrimitives.ReadUInt64LittleEndian(frame[0..8]),
                BinaryPrimitives.ReadDoubleLittleEndian(frame[8..16]),
                BinaryPrimitives.ReadDoubleLittleEndian(frame[16..24]),
                BinaryPrimitives.ReadInt64LittleEndian(frame[24..32]));
    }

    /// <summary>
    /// A driver command: accept, decline, arrived, start, end, cancel.
    /// If your server expects a different shape, this is the only place to change.
    /// </summary>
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
