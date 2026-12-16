using System.Text.RegularExpressions;

namespace OCPPServer;

/// <summary>
/// Firmware images for over-the-air updates (OCPP 1.6 UpdateFirmware). The charger downloads
/// GET /fw/{key}/{file}.bin over HTTPS; the files live in Firmware:Directory (a read-only volume,
/// ~/NablaHome/firmware on the Pi) and are put there by hand (scp).
///
/// The key is in the path, not a header, because the charger only gets a URL. It is a separate
/// secret (Firmware:DownloadKey, HOME_FIRMWARE_KEY): images contain the charger's Wi-Fi credentials.
/// No key configured = endpoint off. Wrong key or file → 404 (does not reveal that the endpoint exists).
/// </summary>
public static partial class FirmwareFiles
{
    public const string RouteTemplate = "/fw/{key}/{filename}";

    [GeneratedRegex(@"^[A-Za-z0-9][A-Za-z0-9._-]{0,99}\.bin$")]
    private static partial Regex FileNameRegex();

    [GeneratedRegex(@"/fw/[^/""\s]+/")]
    private static partial Regex KeyInUrlRegex();

    /// <summary>Hides the download key in firmware URLs (/fw/{key}/...) before a command is logged.</summary>
    public static string MaskKeys(string text) => KeyInUrlRegex().Replace(text, "/fw/***/");

    /// <summary>Plain file name ending in .bin: no directories, no "..", no hidden files.</summary>
    public static bool IsValidFileName(string? name) =>
        !string.IsNullOrEmpty(name) && FileNameRegex().IsMatch(name) && !name.Contains("..");

    /// <summary>Full path of an existing image, or null (bad key, bad name, missing file, endpoint off).</summary>
    public static string? Resolve(string? key, string? fileName, string? expectedKey, string directory)
    {
        if (!AdminKeyMiddleware.IsAuthorized(key, expectedKey)) return null;
        if (!IsValidFileName(fileName)) return null;
        var root = Path.GetFullPath(directory);
        var path = Path.GetFullPath(Path.Combine(root, fileName!));
        if (!path.StartsWith(root.TrimEnd(Path.DirectorySeparatorChar) + Path.DirectorySeparatorChar, StringComparison.Ordinal))
            return null;
        return File.Exists(path) ? path : null;
    }
}
