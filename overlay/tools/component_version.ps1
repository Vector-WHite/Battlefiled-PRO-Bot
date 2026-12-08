# Build entry points and the Frosty SDK fixture use the same checkout metadata.
function Get-ComponentBuildInfo {
    $versionTool = Join-Path $PSScriptRoot '..\gui\release_version.py'
    $json = $null
    if (Get-Command python -CommandType Application -ErrorAction SilentlyContinue) {
        $json = & python $versionTool build-info
    } elseif (Get-Command py -CommandType Application -ErrorAction SilentlyContinue) {
        $json = & py -3 $versionTool build-info
    } else {
        throw "Neither python nor py found on PATH"
    }
    if ($LASTEXITCODE -ne 0) { throw "Cannot read component build info ($LASTEXITCODE)" }
    $info = ($json -join [Environment]::NewLine) | ConvertFrom-Json
    if (-not $info.git_commit) { $info.git_commit = 'unknown' }
    if (-not $info.revision) { $info.revision = 'unknown' }
    return $info
}

function New-AssemblyVersionSource {
    $info = Get-ComponentBuildInfo
    $source = [IO.Path]::GetTempFileName()
    try {
        $metadata = @"
using System.Reflection;
[assembly: AssemblyVersion("$($info.windows_version)")]
[assembly: AssemblyFileVersion("$($info.windows_version)")]
[assembly: AssemblyInformationalVersion(BF1Bot.ReleaseInfo.Version)]
[assembly: AssemblyDescription("git=$($info.git_commit) revision=$($info.revision)")]

namespace BF1Bot {
    internal static class ReleaseInfo {
        internal const string Version = "$($info.version)";
    }
}
"@
        [IO.File]::WriteAllText($source, $metadata, [Text.Encoding]::ASCII)
        return $source
    } catch {
        [IO.File]::Delete($source)
        throw
    }
}
