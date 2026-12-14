using Microsoft.AspNetCore.Http;
using Microsoft.AspNetCore.Routing;
using Microsoft.AspNetCore.Routing.Patterns;
using Microsoft.Extensions.Configuration;
using OCPPServer;
using Xunit;

namespace OCPPServer.Tests;

public class AdminKeyMiddlewareTests
{
    private const string Key = "test-admin-key-0123456789abcdef";

    private static async Task<(int Status, bool Reached)> Run(string path, string? header, string? configuredKey = Key,
        string method = "GET", string? routePattern = null)
    {
        var config = new ConfigurationBuilder()
            .AddInMemoryCollection(new Dictionary<string, string?> { ["AdminKey"] = configuredKey })
            .Build();
        var reached = false;
        var mw = new AdminKeyMiddleware(_ => { reached = true; return Task.CompletedTask; }, config);

        var ctx = new DefaultHttpContext();
        ctx.Request.Method = method;
        ctx.Request.Path   = path;
        if (header != null) ctx.Request.Headers[AdminKeyMiddleware.HeaderName] = header;
        if (routePattern != null)
            ctx.SetEndpoint(new RouteEndpoint(_ => Task.CompletedTask, RoutePatternFactory.Parse(routePattern), 0, null, null));

        await mw.InvokeAsync(ctx);
        return (ctx.Response.StatusCode, reached);
    }

    // Every admin endpoint mapped in Program.cs (traces excluded: own ?key=).
    [Theory]
    [InlineData("GET",   "/api/admin/plugs")]
    [InlineData("GET",   "/api/admin/plugs/wbx669850")]
    [InlineData("POST",  "/api/admin/plugs/wbx669850/diagnostics")]
    [InlineData("PUT",   "/api/admin/plugs/wbx669850")]
    [InlineData("GET",   "/api/admin/error-logs")]
    [InlineData("PATCH", "/api/admin/error-logs/5/solve")]
    [InlineData("GET",   "/API/Admin/plugs")]          // routing is case-insensitive
    [InlineData("GET",   "/api/admin")]
    public async Task Admin_endpoints_without_key_are_401(string method, string path)
    {
        var (status, reached) = await Run(path, header: null, method: method);
        Assert.Equal(401, status);
        Assert.False(reached);
    }

    [Theory]
    [InlineData("wrong-key")]
    [InlineData("")]
    [InlineData("test-admin-key-0123456789abcde")]   // prefix of the real key
    [InlineData("test-admin-key-0123456789abcdefX")]
    public async Task Wrong_key_is_401(string header)
    {
        var (status, reached) = await Run("/api/admin/plugs", header);
        Assert.Equal(401, status);
        Assert.False(reached);
    }

    [Fact]
    public async Task Correct_key_passes()
    {
        var (status, reached) = await Run("/api/admin/plugs/30011", Key);
        Assert.Equal(200, status);
        Assert.True(reached);
    }

    [Theory]
    [InlineData(null)]
    [InlineData("")]
    public async Task No_configured_key_fails_closed(string? configured)
    {
        Assert.False((await Run("/api/admin/plugs", header: "", configuredKey: configured)).Reached);
        Assert.False((await Run("/api/admin/plugs", header: "anything", configuredKey: configured)).Reached);
    }

    [Theory]
    [InlineData("/ws/30011")]
    [InlineData("/api/admin/traces")]
    [InlineData("/api/admin/traces/OCPP_Trace1.txt")]
    [InlineData("/api/administrator")]
    [InlineData("/")]
    public async Task Charger_websocket_and_traces_are_not_guarded(string path)
    {
        var (status, reached) = await Run(path, header: null);
        Assert.Equal(200, status);
        Assert.True(reached);
    }

    [Fact]
    public async Task Matched_admin_route_is_guarded_even_if_raw_path_looks_different()
    {
        var (status, reached) = await Run("//api//admin/plugs", header: null, routePattern: "/api/admin/plugs");
        Assert.Equal(401, status);
        Assert.False(reached);
    }

    [Fact]
    public async Task Double_slashes_in_path_are_guarded()
    {
        Assert.False((await Run("//api/admin/plugs", header: null)).Reached);
        Assert.False((await Run("/api//admin/plugs", header: null)).Reached);
    }

    /// <summary>Regression guard: a new admin route added to Program.cs must fall under the middleware.</summary>
    [Fact]
    public void Every_admin_route_in_Program_cs_is_guarded_except_traces()
    {
        var program = Path.Combine(FindRepoRoot(), "EVOCPP", "OCPPServer", "Program.cs");
        var routes = System.Text.RegularExpressions.Regex
            .Matches(File.ReadAllText(program), "app\\.Map(?:Get|Post|Put|Patch|Delete)?\\(\"(/api/[^\"]+)\"")
            .Select(m => m.Groups[1].Value)
            .ToList();

        Assert.Contains("/api/admin/plugs", routes);
        Assert.All(routes.Where(r => r.StartsWith("/api/admin") && !r.StartsWith("/api/admin/traces")),
            r => Assert.True(AdminKeyMiddleware.IsAdminPath(r), r));
    }

    private static string FindRepoRoot()
    {
        for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir != null; dir = dir.Parent)
            if (Directory.Exists(Path.Combine(dir.FullName, "EVOCPP", "OCPPServer"))) return dir.FullName;
        throw new DirectoryNotFoundException("repo root with EVOCPP/OCPPServer not found");
    }
}
