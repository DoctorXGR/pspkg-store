param([string]$Host_ = "192.168.137.133", [int]$Port = 2121, [string]$Remote, [string]$Out)
$r = [System.Net.FtpWebRequest]::Create("ftp://${Host_}:${Port}${Remote}")
$r.Method = [System.Net.WebRequestMethods+Ftp]::DownloadFile
$r.Credentials = New-Object System.Net.NetworkCredential("anonymous", "")
$r.UsePassive = $true; $r.UseBinary = $true; $r.KeepAlive = $false; $r.Timeout = 15000
$resp = $r.GetResponse()
$fs = [System.IO.File]::Create($Out)
$resp.GetResponseStream().CopyTo($fs)
$fs.Close(); $resp.Close()
Write-Output ("downloaded {0} -> {1} ({2} bytes)" -f $Remote, $Out, (Get-Item $Out).Length)
