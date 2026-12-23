param(
  [Parameter(Mandatory = $true)][string]$Host_,
  [string]$PackageDir = (Join-Path $PSScriptRoot "..\package\PPSA99423"),
  [int]$Port = 2121,
  [string]$RemoteRoot = "/data/homebrew/PPSA99423"
)
$ErrorActionPreference = "Stop"
function New-FtpReq([string]$path, [string]$method) {
    $r = [System.Net.FtpWebRequest]::Create("ftp://${Host_}:${Port}${path}")
    $r.Method = $method
    $r.Credentials = New-Object System.Net.NetworkCredential("anonymous", "")
    $r.UsePassive = $true
    $r.UseBinary = $true
    $r.KeepAlive = $false
    $r.Timeout = 15000
    $r.ReadWriteTimeout = 300000
    return $r
}
function Ensure-Dir([string]$dir) {
    $cur = ""
    foreach ($p in $dir.Trim("/").Split("/")) {
        $cur += "/" + $p
        try { $r = New-FtpReq ($cur + "/") ([System.Net.WebRequestMethods+Ftp]::MakeDirectory); $r.GetResponse().Close() } catch { }
    }
}
$root = (Resolve-Path -LiteralPath $PackageDir).Path
$count = 0
Get-ChildItem -LiteralPath $root -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($root.Length).Replace("\", "/")
    $remote = $RemoteRoot + $rel
    Ensure-Dir ([System.IO.Path]::GetDirectoryName($remote).Replace("\", "/"))
    $req = New-FtpReq $remote ([System.Net.WebRequestMethods+Ftp]::UploadFile)
    $req.ContentLength = $_.Length
    $fs = [System.IO.File]::OpenRead($_.FullName)
    try { $st = $req.GetRequestStream(); $fs.CopyTo($st, 262144); $st.Close() } finally { $fs.Close() }
    $resp = $req.GetResponse(); $resp.Close()
    $count++
    Write-Output ("  uploaded {0} ({1} bytes)" -f $rel, $_.Length)
}
Write-Output ("deployed {0} files -> ftp://{1}:{2}{3}" -f $count, $Host_, $Port, $RemoteRoot)
