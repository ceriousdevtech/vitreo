param(
    [Parameter(Mandatory)][string]$CefClient,
    [string]$Probe = (Join-Path $PSScriptRoot 'probe.html'),
    [ValidateSet('script', 'layout', 'paint')][string[]]$Mode = @('script', 'layout', 'paint'),
    [ValidateRange(1, 96)][int]$ScriptRepeat = 1,
    [ValidateRange(1, 300)][int]$TimeoutSeconds = 60
)

$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $CefClient).ProviderPath
$page = [Uri]::new((Resolve-Path -LiteralPath $Probe).ProviderPath)
if ((Get-Process -Id $PID).SessionId -eq 0) {
    throw 'Run in an interactive session so CEF can present a window.'
}

foreach ($case in $Mode) {
    $profile = Join-Path ([IO.Path]::GetTempPath()) ('cef-offline-' + [Guid]::NewGuid())
    $query = if ($case -eq 'script') { "?repeat=$ScriptRepeat" } else { '' }
    $url = $page.AbsoluteUri + $query + '#' + $case
    $launchArguments = '"--url={0}" "--cache-path={1}"' -f $url, $profile
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $process = Start-Process -FilePath $exe -ArgumentList $launchArguments -PassThru
    $finished = $false
    try {
        while ($clock.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
            $process.Refresh()
            if ($process.HasExited) { throw "CEF exited in ${case}: $($process.ExitCode)" }
            $title = $process.MainWindowTitle
            if ($title -like '*Offline probe error:*') { throw $title }
            if ($title -match 'Offline probe (\{.*\})') {
                $result = $Matches[1] | ConvertFrom-Json
                if ($result.mode -ne $case -or $result.version -ne 1) {
                    throw "Unexpected result for ${case}: $title"
                }
                [ordered]@{ receiptMs = $clock.ElapsedMilliseconds; result = $result } |
                    ConvertTo-Json -Depth 4 -Compress
                $finished = $true
                break
            }
            Start-Sleep -Milliseconds 75
        }
        if (-not $finished) {
            throw "Timed out in ${case}; last window title: $title"
        }
    } finally {
        if (-not $process.HasExited) {
            $null = $process.CloseMainWindow()
            if (-not $process.WaitForExit(5000)) { $process.Kill() }
        }
        $process.Dispose()
    }
}
