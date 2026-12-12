using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace DPIAkio.Services;

/// <summary>
/// Makes Chromium-based browsers (Chrome, Edge, Cốc Cốc, Brave, Opera…) drop their own DNS cache.
/// </summary>
/// <remarks>
/// These browsers resolve names themselves and keep answers for the record's TTL, apart from the Windows
/// resolver cache (so <c>DnsFlushResolverCache</c> does not reach them). A lookup made while goodbyedpi was
/// not filtering yet (browser opened before the app at logon, a restart, the DNS speed test) gets the ISP's
/// poisoned answer, typically 127.0.0.1, and the site fails with ERR_CONNECTION_REFUSED until the browser
/// is restarted. Chromium watches the hosts file and clears its whole host cache when the file's entries
/// change, so we add an entry for a reserved <c>.invalid</c> name (affects no real site) and remove it again.
/// </remarks>
public static class BrowserDnsCache
{
    private const string Tag = "#DPIAkio-dns-flush";

    /// <summary>How long the entry stays: the browsers' file watchers must re-read the file while it is there.</summary>
    private static readonly TimeSpan Hold = TimeSpan.FromSeconds(2);

    // byte <-> char 1:1, so whatever the file's encoding, bytes we do not touch are written back unchanged
    private static readonly Encoding Bytes = Encoding.Latin1;
    private static readonly Regex OurLines = new(@"^[^\r\n]*" + Regex.Escape(Tag) + @"[^\r\n]*(\r?\n)?", RegexOptions.Multiline);
    private static readonly SemaphoreSlim Gate = new(1, 1);

    public static string HostsPath { get; } = FindHostsPath();

    /// <summary>Returns null on success, otherwise why it failed.</summary>
    public static async Task<string?> FlushAsync()
    {
        await Gate.WaitAsync();
        string? error = null;
        try
        {
            var line = $"0.0.0.0 flush-{Guid.NewGuid():N}.dpiakio.invalid {Tag}";
            await Task.Run(() => Append(line));
            await Task.Delay(Hold);
        }
        catch (Exception ex) { error = ex.Message; }
        finally
        {
            try { await Task.Run(RemoveEntries); }
            catch (Exception ex) { error ??= ex.Message; }
            Gate.Release();
        }
        return error;
    }

    /// <summary>Remove entries left behind if the app was killed in the middle of <see cref="FlushAsync"/>.</summary>
    public static async Task CleanupAsync()
    {
        await Gate.WaitAsync();
        try { await Task.Run(RemoveEntries); }
        catch { }
        finally { Gate.Release(); }
    }

    /// <summary>Synchronous cleanup for app exit.</summary>
    public static void CleanupNow()
    {
        try { RemoveEntries(); } catch { }
    }

    private static void Append(string line)
    {
        using var fs = new FileStream(HostsPath, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite);
        Span<byte> head = stackalloc byte[2];
        if (fs.Read(head) == 2 && (head[0], head[1]) is (0xFF, 0xFE) or (0xFE, 0xFF))
            throw new NotSupportedException("file hosts dùng mã UTF-16");

        bool needNewline = false;
        if (fs.Length > 0)
        {
            fs.Seek(-1, SeekOrigin.End);
            needNewline = fs.ReadByte() != '\n';
        }
        fs.Seek(0, SeekOrigin.End);
        fs.Write(Bytes.GetBytes((needNewline ? "\r\n" : "") + line + "\r\n"));
    }

    private static void RemoveEntries()
    {
        if (!File.Exists(HostsPath)) return;
        var text = Bytes.GetString(File.ReadAllBytes(HostsPath));
        if (!text.Contains(Tag, StringComparison.Ordinal)) return;

        var cleaned = Bytes.GetBytes(OurLines.Replace(text, ""));
        using var fs = new FileStream(HostsPath, FileMode.Open, FileAccess.Write, FileShare.ReadWrite);
        fs.Write(cleaned);
        fs.SetLength(cleaned.Length);
    }

    private static string FindHostsPath()
    {
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Services\Tcpip\Parameters");
            if (key?.GetValue("DataBasePath") is string dir && dir.Length > 0)
                return Path.Combine(Environment.ExpandEnvironmentVariables(dir), "hosts");
        }
        catch { }
        return Path.Combine(Environment.SystemDirectory, "drivers", "etc", "hosts");
    }
}
