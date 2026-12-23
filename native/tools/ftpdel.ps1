param([string]$Host_ = "192.168.137.133", [int]$Port = 2121, [string]$Remote)
$r = [System.Net.FtpWebRequest]::Create("ftp://${Host_}:${Port}${Remote}")
$r.Method = [System.Net.WebRequestMethods+Ftp]::DeleteFile
$r.Credentials = New-Object System.Net.NetworkCredential("anonymous", "")
$r.UsePassive = $true; $r.KeepAlive = $false; $r.Timeout = 15000
try { $r.GetResponse().Close(); Write-Output "deleted $Remote" } catch { Write-Output "delete failed $Remote : $($_.Exception.Message)" }
