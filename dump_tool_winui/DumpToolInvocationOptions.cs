namespace SkyrimDiagDumpToolWinUI;

internal sealed class DumpToolInvocationOptions
{
    public string? DumpPath { get; set; }
    public string? OutDir { get; set; }
    public string? Language { get; set; }
    public bool Headless { get; set; }
    public bool Debug { get; set; }
    public int? WaitAnalysisPid { get; set; }
    // null: neither --allow-online-symbols nor --no-online-symbols, so the
    // analyzer follows SKYRIMDIAG_ALLOW_ONLINE_SYMBOLS as the CLI does.
    public bool? AllowOnlineSymbols { get; set; }
    public bool OnlineSymbolsEnabled => AllowOnlineSymbols ??
        (Environment.GetEnvironmentVariable("SKYRIMDIAG_ALLOW_ONLINE_SYMBOLS")?.ToLowerInvariant() is "1" or "true" or "yes" or "on");

    // The analyzer's tokens (I18nCore ParseLanguageTokenAscii): ko, kor, korean.
    public static bool IsKoreanLanguageToken(string? token) =>
        string.Equals(token, "ko", StringComparison.OrdinalIgnoreCase) ||
        string.Equals(token, "kor", StringComparison.OrdinalIgnoreCase) ||
        string.Equals(token, "korean", StringComparison.OrdinalIgnoreCase);

    public static DumpToolInvocationOptions Parse(IReadOnlyList<string> args)
    {
        var options = new DumpToolInvocationOptions();

        for (var i = 0; i < args.Count; i++)
        {
            var a = args[i];

            if (string.Equals(a, "--wait-analysis-pid", StringComparison.OrdinalIgnoreCase) && i + 1 < args.Count)
            {
                if (int.TryParse(args[i + 1], out var pid))
                {
                    options.WaitAnalysisPid = pid > 0 ? pid : null;
                    ++i;
                }
                continue;
            }

            if (string.Equals(a, "--out-dir", StringComparison.OrdinalIgnoreCase) && i + 1 < args.Count)
            {
                options.OutDir = args[++i];
                continue;
            }

            if ((string.Equals(a, "--lang", StringComparison.OrdinalIgnoreCase) ||
                 string.Equals(a, "--language", StringComparison.OrdinalIgnoreCase)) && i + 1 < args.Count)
            {
                options.Language = args[++i];
                continue;
            }

            // For the launcher, which logs a crash of this viewer.
            if (string.Equals(a, "--helper-run", StringComparison.OrdinalIgnoreCase) && i + 1 < args.Count)
            {
                ++i;
                continue;
            }

            if (string.Equals(a, "--headless", StringComparison.OrdinalIgnoreCase))
            {
                options.Headless = true;
                continue;
            }

            if (string.Equals(a, "--debug", StringComparison.OrdinalIgnoreCase))
            {
                options.Debug = true;
                continue;
            }

            if (string.Equals(a, "--allow-online-symbols", StringComparison.OrdinalIgnoreCase))
            {
                options.AllowOnlineSymbols = true;
                continue;
            }

            if (string.Equals(a, "--no-online-symbols", StringComparison.OrdinalIgnoreCase))
            {
                options.AllowOnlineSymbols = false;
                continue;
            }

            if (string.Equals(a, "--help", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(a, "-h", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(a, "/?", StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }

            // This also accepts the helper's legacy --simple-ui and --advanced-ui flags.
            if (a.StartsWith("-", StringComparison.Ordinal))
            {
                continue;
            }

            if (string.IsNullOrWhiteSpace(options.DumpPath))
            {
                options.DumpPath = a;
            }
        }

        return options;
    }
}
