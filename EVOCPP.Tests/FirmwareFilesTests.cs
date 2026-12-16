using Newtonsoft.Json.Linq;
using OCPPServer;
using Xunit;

public class FirmwareFilesTests : IDisposable
{
    private readonly string _dir = Path.Combine(Path.GetTempPath(), "fw-tests-" + Guid.NewGuid().ToString("N"));
    private const string Key = "0123456789abcdef0123456789abcdef";

    public FirmwareFilesTests()
    {
        Directory.CreateDirectory(_dir);
        File.WriteAllBytes(Path.Combine(_dir, "ev-charger-esp-1.1.0.bin"), new byte[] { 1, 2, 3 });
        File.WriteAllText(Path.Combine(Path.GetTempPath(), "fw-outside.bin"), "x");
    }

    public void Dispose() => Directory.Delete(_dir, true);

    [Theory]
    [InlineData("ev-charger-esp-1.1.0.bin", true)]
    [InlineData("a.bin", true)]
    [InlineData("../fw-outside.bin", false)]
    [InlineData("..bin", false)]
    [InlineData("x..y.bin", false)]
    [InlineData(".hidden.bin", false)]
    [InlineData("dir/a.bin", false)]
    [InlineData("dir\\a.bin", false)]
    [InlineData("a.exe", false)]
    [InlineData("a.bin.txt", false)]
    [InlineData("", false)]
    [InlineData(null, false)]
    public void FileName(string? name, bool ok) => Assert.Equal(ok, FirmwareFiles.IsValidFileName(name));

    [Fact]
    public void Resolves_existing_file_with_the_right_key() =>
        Assert.NotNull(FirmwareFiles.Resolve(Key, "ev-charger-esp-1.1.0.bin", Key, _dir));

    [Theory]
    [InlineData("wrong-key")]
    [InlineData("")]
    [InlineData(null)]
    public void Wrong_key_gives_nothing(string? key) =>
        Assert.Null(FirmwareFiles.Resolve(key, "ev-charger-esp-1.1.0.bin", Key, _dir));

    [Theory]
    [InlineData(null)]
    [InlineData("")]
    public void No_key_configured_means_off(string? expected) =>
        Assert.Null(FirmwareFiles.Resolve(expected, "ev-charger-esp-1.1.0.bin", expected, _dir));

    [Fact]
    public void Missing_file_gives_nothing() =>
        Assert.Null(FirmwareFiles.Resolve(Key, "other.bin", Key, _dir));

    [Fact]
    public void Cannot_leave_the_directory() =>
        Assert.Null(FirmwareFiles.Resolve(Key, "../fw-outside.bin", Key, _dir));
}

public class UpdateFirmwareDevCallTests
{
    [Theory]
    [InlineData("{\"location\":\"https://home-ocpp.example/fw/k/a.bin\",\"retrieveDate\":\"2026-12-15T10:00:00Z\"}", true)]
    [InlineData("{\"location\":\"https://home-ocpp.example/fw/k/a.bin\",\"retrieveDate\":\"2026-12-15T10:00:00Z\",\"retries\":2}", true)]
    [InlineData("{\"location\":\"http://home-ocpp.example/fw/k/a.bin\",\"retrieveDate\":\"2026-12-15T10:00:00Z\"}", false)]
    [InlineData("{\"location\":\"ftp://x/a.bin\",\"retrieveDate\":\"2026-12-15T10:00:00Z\"}", false)]
    [InlineData("{\"location\":\"https://home-ocpp.example/fw/k/a.bin\"}", false)]
    [InlineData("{\"location\":\"https://home-ocpp.example/fw/k/a.bin\",\"retrieveDate\":\"soon\"}", false)]
    [InlineData("{\"retrieveDate\":\"2026-12-15T10:00:00Z\"}", false)]
    [InlineData("{\"location\":42,\"retrieveDate\":\"2026-12-15T10:00:00Z\"}", false)]
    public void Validates_location_and_date(string payload, bool ok) =>
        Assert.Equal(ok, DevCalls.Validate("UpdateFirmware", JObject.Parse(payload)) is null);
}

public class FirmwareKeyMaskTests
{
    [Fact]
    public void Masks_key_in_command_json() =>
        Assert.Equal("{\"location\":\"https://h/fw/***/a.bin\",\"x\":1}",
                     FirmwareFiles.MaskKeys("{\"location\":\"https://h/fw/39edb4f6aa/a.bin\",\"x\":1}"));

    [Fact]
    public void Leaves_other_text_alone() =>
        Assert.Equal("no firmware here /ws/30011", FirmwareFiles.MaskKeys("no firmware here /ws/30011"));
}
