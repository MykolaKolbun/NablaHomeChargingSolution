using Newtonsoft.Json.Linq;

namespace OCPPServer;

/// <summary>
/// Developer tooling: raw OCPP 1.6 calls requested by EVHomeAPI's dev endpoints
/// (command.dev.call → charger.dev.call.response). Only whitelisted actions — no
/// RemoteStart/Stop or charging profiles here, those have their own validated commands.
/// </summary>
public static class DevCalls
{
    public static readonly IReadOnlySet<string> AllowedActions = new HashSet<string>(StringComparer.Ordinal)
    {
        "GetConfiguration",
        "ChangeConfiguration",
        "TriggerMessage",
        "DataTransfer",
        "Reset",
        "UnlockConnector",
        "ClearCache",
        "GetCompositeSchedule",
        "GetLocalListVersion",
        "UpdateFirmware",
    };

    /// <summary>Validates the action and the minimal payload shape. Returns null when OK, else the reason.</summary>
    public static string? Validate(string? action, JObject? payload)
    {
        if (string.IsNullOrEmpty(action) || !AllowedActions.Contains(action))
            return $"Action '{action}' is not allowed";
        payload ??= new JObject();

        return action switch
        {
            "ChangeConfiguration" when payload["key"]?.Type != JTokenType.String || payload["value"] is null
                => "ChangeConfiguration needs string 'key' and 'value'",
            "TriggerMessage" when payload["requestedMessage"]?.Type != JTokenType.String
                => "TriggerMessage needs 'requestedMessage'",
            "DataTransfer" when payload["vendorId"]?.Type != JTokenType.String
                => "DataTransfer needs 'vendorId'",
            "Reset" when (string?)payload["type"] is not ("Soft" or "Hard")
                => "Reset needs 'type' Soft or Hard",
            "UnlockConnector" when payload["connectorId"]?.Type != JTokenType.Integer
                => "UnlockConnector needs integer 'connectorId'",
            "GetCompositeSchedule" when payload["connectorId"]?.Type != JTokenType.Integer || payload["duration"]?.Type != JTokenType.Integer
                => "GetCompositeSchedule needs integer 'connectorId' and 'duration'",
            "UpdateFirmware" when !IsHttpsUrl(payload["location"]) || payload["retrieveDate"]?.Type is not (JTokenType.Date or JTokenType.String)
                                  || !DateTimeOffset.TryParse(payload["retrieveDate"]!.ToString(Newtonsoft.Json.Formatting.None).Trim('"'), out _)
                => "UpdateFirmware needs https 'location' and ISO 'retrieveDate'",
            _ => null,
        };
    }

    // The charger (ESP32) only accepts https; the URL carries a secret key, so never plain http.
    private static bool IsHttpsUrl(JToken? token) =>
        token?.Type == JTokenType.String &&
        Uri.TryCreate((string?)token, UriKind.Absolute, out var uri) && uri.Scheme == Uri.UriSchemeHttps;
}
