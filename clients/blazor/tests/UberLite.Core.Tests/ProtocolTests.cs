using System.Text.Json;
using UberLite.Core;
using Xunit;

namespace UberLite.Core.Tests;

public class ProtocolTests
{
    [Fact]
    public void Ping_is_32_bytes_in_the_servers_field_order()
    {
        var frame = Protocol.EncodePing(7, 32.7767, -96.7970, 1_765_000_000_123);

        Assert.Equal(32, frame.Length);
        Assert.Equal(7UL, BitConverter.ToUInt64(frame, 0));          // seq    bytes 0..7
        Assert.Equal(32.7767, BitConverter.ToDouble(frame, 8));        // lat    bytes 8..15
        Assert.Equal(-96.7970, BitConverter.ToDouble(frame, 16));      // lng    bytes 16..23
        Assert.Equal(1_765_000_000_123L, BitConverter.ToInt64(frame, 24)); // ts_ms bytes 24..31
    }

    [Fact]
    public void Ping_is_little_endian_byte_for_byte()
    {
        // seq = 1 must be 01 00 00 00 00 00 00 00, like memcpy of a uint64 on x86.
        var frame = Protocol.EncodePing(1, 0, 0, 0);
        Assert.Equal(new byte[] { 1, 0, 0, 0, 0, 0, 0, 0 }, frame[..8]);
        // 1.0 as an IEEE-754 double, little-endian: 00 00 00 00 00 00 F0 3F
        var one = Protocol.EncodePing(0, 1.0, 0, 0);
        Assert.Equal(new byte[] { 0, 0, 0, 0, 0, 0, 0xF0, 0x3F }, one[8..16]);
    }

    [Fact]
    public void Ping_round_trips()
    {
        var frame = Protocol.EncodePing(ulong.MaxValue, -33.8688, 151.2093, -1);
        var (seq, lat, lng, ts) = Protocol.DecodePing(frame);
        Assert.Equal(ulong.MaxValue, seq);
        Assert.Equal(-33.8688, lat);
        Assert.Equal(151.2093, lng);
        Assert.Equal(-1, ts);
    }

    [Fact]
    public void Decode_rejects_wrong_size()
    {
        Assert.Throws<ArgumentException>(() => Protocol.DecodePing(new byte[31]));
        Assert.Throws<ArgumentException>(() => Protocol.DecodePing(new byte[33]));
    }

    [Fact]
    public void Command_is_json_with_type_and_trip_id()
    {
        var json = JsonSerializer.Deserialize<JsonElement>(Protocol.Command(Protocol.Commands.Accept, 2775));
        Assert.Equal("accept", json.GetProperty("type").GetString());
        Assert.Equal(2775, json.GetProperty("trip_id").GetInt64());
    }
}
