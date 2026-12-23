param([string]$Host_ = "192.168.137.133", [int]$Port = 2121, [string]$Local, [string]$Remote)
$ErrorActionPreference = "Stop"
function Req([string]$p, [string]$m) {
    $r = [System.Net.FtpWebRequest]::Create("ftp://${Host_}:${Port}${p}")
    $r.Method = $m
    $r.Credentials = New-Object System.Net.NetworkCredential("anonymous", "")
    $r.UsePassive = $true; $r.UseBinary = $true; $r.KeepAlive = $false; $r.Timeout = 15000; $r.ReadWriteTimeout = 300000
    return $r
}
if ($Local) {
    $fi = Get-Item -LiteralPath $Local
    $r = Req $Remote ([System.Net.WebRequestMethods+Ftp]::UploadFile)
    $r.ContentLength = $fi.Length
    $fs = [System.IO.File]::OpenRead($fi.FullName)
    try { $st = $r.GetRequestStream(); $fs.CopyTo($st, 262144); $st.Close() } finally { $fs.Close() }
    $r.GetResponse().Close()
    Write-Output ("uploaded {0} ({1} bytes) -> {2}" -f $fi.Name, $fi.Length, $Remote)
} else {
    $r = Req $Remote ([System.Net.WebRequestMethods+Ftp]::ListDirectoryDetails)
    $resp = $r.GetResponse()
    $sr = New-Object System.IO.StreamReader($resp.GetResponseStream())
    $txt = $sr.ReadToEnd(); $resp.Close()
    $txt -split "`r?`n" | Where-Object { $_ } | ForEach-Object { Write-Output $_ }
}
