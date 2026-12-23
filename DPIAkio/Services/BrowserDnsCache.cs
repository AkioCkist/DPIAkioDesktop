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
        try
        {
            var line = $"0.0.0.0 flush-{Guid.NewGuid():N}.dpiakio.invalid {Tag}";
            var error = await TryAsync(() => Append(line));
            if (error != null) return error;
            await Task.Delay(Hold);
            // The browsers have already flushed; an entry we cannot remove yet is harmless, so just keep trying.
            if (await TryAsync(RemoveEntries) != null) _ = RemoveLaterAsync();
            return null;
        }
        finally { Gate.Release(); }
    }

    /// <summary>
    /// Other programs (antivirus, Docker, the DNS client…) open the hosts file as soon as it changes and may
    /// deny us access for a moment, so one failed attempt means nothing. Returns null on success.
    /// </summary>
    private static async Task<string?> TryAsync(Action action)
    {
        for (int attempt = 1; ; attempt++)
        {
            try { await Task.Run(action); return null; }
            catch (Exception ex) when (attempt < 5 && ex is (IOException or UnauthorizedAccessException))
            {
                await Task.Delay(200 * attempt);
            }
            catch (Exception ex) { return ex.Message; }
        }
    }

    private static async Task RemoveLaterAsync()
    {
        foreach (var seconds in (int[])[5, 15, 30, 60, 120, 300])
        {
            await Task.Delay(TimeSpan.FromSeconds(seconds));
            await Gate.WaitAsync();
            try { if (await TryAsync(RemoveEntries) == null) return; }
            finally { Gate.Release(); }
        }
    }

    /// <summary>Remove entries left behind if the app was killed in the middle of <see cref="FlushAsync"/>.</summary>
    public static async Task CleanupAsync()
    {
        await Gate.WaitAsync();
        try { await TryAsync(RemoveEntries); }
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
        // Read with full sharing (File.ReadAllBytes fails while anyone has the file open for writing)
        string text;
        using (var rs = new FileStream(HostsPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
        using (var ms = new MemoryStream())
        {
            rs.CopyTo(ms);
            text = Bytes.GetString(ms.ToArray());
        }
        if (!text.Contains(Tag, StringComparison.Ordinal)) return;

        var cleaned = Bytes.GetBytes(OurLines.Replace(text, ""));
        using var fs = new FileStream(HostsPath, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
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
