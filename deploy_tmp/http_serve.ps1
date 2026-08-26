$listener = [System.Net.HttpListener]::new()
$listener.Prefixes.Add("http://192.168.2.66:18080/")
$listener.Start()
Write-Host "HTTP listening on 192.168.2.66:18080"
while ($listener.IsListening) {
    try {
        $ctx = $listener.GetContext()
        $name = [System.IO.Path]::GetFileName($ctx.Request.Url.AbsolutePath)
        $path = Join-Path "D:\work\fcc\deploy_tmp" $name
        if (Test-Path $path) {
            $bytes = [System.IO.File]::ReadAllBytes($path)
            $ctx.Response.ContentType = "application/octet-stream"
            $ctx.Response.ContentLength64 = $bytes.Length
            $ctx.Response.OutputStream.Write($bytes, 0, $bytes.Length)
        } else {
            $ctx.Response.StatusCode = 404
        }
    } catch {}
    try { $ctx.Response.Close() } catch {}
}
