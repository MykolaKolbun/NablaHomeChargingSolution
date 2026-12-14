using System.Security.Cryptography;
using System.Text;
using Microsoft.AspNetCore.Routing;

namespace OCPPServer;

/// <summary>
/// Guards the admin REST (/api/admin/*): requires header X-Admin-Key equal to config AdminKey
/// (same secret as EVHomeAPI's AdminKey, HOME_ADMIN_KEY in ~/NablaHome/.env), compared in
/// constant time. Fails closed: with no AdminKey configured every admin call gets 401.
///
/// Not guarded here: the OCPP WebSocket /ws/{id} (chargers) and /api/admin/traces* (their own
/// ?key= Trace:DownloadKey, so existing download links keep working).
///
/// Both the raw path and the matched route are checked, so odd spellings of the path
/// (case, double slashes) cannot reach an admin endpoint without the key.
/// </summary>
public sealed class AdminKeyMiddleware(RequestDelegate next, IConfiguration config)
{
    public const string HeaderName = "X-Admin-Key";
    public const string ConfigKey  = "AdminKey";

    public Task InvokeAsync(HttpContext context)
    {
        if (!RequiresKey(context) || IsAuthorized(context.Request.Headers[HeaderName].FirstOrDefault(), config[ConfigKey]))
            return next(context);

        context.Response.StatusCode = StatusCodes.Status401Unauthorized;
        return Task.CompletedTask;
    }

    public static bool RequiresKey(HttpContext context)
    {
        if (IsAdminPath(context.Request.Path.Value)) return true;
        var pattern = (context.GetEndpoint() as RouteEndpoint)?.RoutePattern.RawText;
        return IsAdminPath(pattern);
    }

    public static bool IsAdminPath(string? path)
    {
        if (string.IsNullOrEmpty(path)) return false;
        // Normalise "//api//admin/..." and "api/admin" (route patterns have no leading slash).
        var segments = path.Split('/', StringSplitOptions.RemoveEmptyEntries);
        if (segments.Length < 2 ||
            !segments[0].Equals("api", StringComparison.OrdinalIgnoreCase) ||
            !segments[1].Equals("admin", StringComparison.OrdinalIgnoreCase))
            return false;
        return !(segments.Length >= 3 && segments[2].Equals("traces", StringComparison.OrdinalIgnoreCase));
    }

    public static bool IsAuthorized(string? provided, string? expected) =>
        !string.IsNullOrEmpty(expected) && !string.IsNullOrEmpty(provided) &&
        CryptographicOperations.FixedTimeEquals(Encoding.UTF8.GetBytes(expected), Encoding.UTF8.GetBytes(provided));
}
