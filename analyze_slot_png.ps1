Add-Type -AssemblyName System.Drawing
$dir = "D:\work\fcc\.peng\fix\build_RelWithDebInfo\RelWithDebInfo"
foreach($n in 82..91){
  $f = Join-Path $dir ("auto_test_wingtex_slot{0}.png" -f $n)
  if(-not (Test-Path $f)){ Write-Output ("slot{0}: MISSING" -f $n); continue }
  $bmp=[System.Drawing.Bitmap]::FromFile($f)
  $checker=0;$white=0;$other=0;$total=0
  for($y=0;$y -lt $bmp.Height;$y+=4){
    for($x=0;$x -lt $bmp.Width;$x+=4){
      $total++
      $p=$bmp.GetPixel($x,$y)
      if(($p.R -eq 200 -and $p.G -eq 200 -and $p.B -eq 200) -or ($p.R -eq 120 -and $p.G -eq 120 -and $p.B -eq 120)){$checker++}
      elseif($p.R -gt 180 -and $p.G -gt 180 -and $p.B -gt 180){$white++}
      else{$other++}
    }
  }
  Write-Output ("slot{0}: total={1} checker={2} white={3} other={4}" -f $n,$total,$checker,$white,$other)
  $bmp.Dispose()
}
