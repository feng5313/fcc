Add-Type -AssemblyName System.Drawing
$dir = "D:\work\fcc\.peng\fix\build_RelWithDebInfo\RelWithDebInfo"
foreach($n in @("hv4_roundhail","hv5_glowhail","hv6_meteoric","hv7_magma","hv8_stardust","hv9_flamestar")){
  $f = Join-Path $dir ("auto_test_bolt_{0}.png" -f $n)
  if(-not (Test-Path $f)){ Write-Output ("{0}: MISSING" -f $n); continue }
  $bmp=[System.Drawing.Bitmap]::FromFile($f)
  $t5=0;$t30=0;$t80=0; $minX=9999;$minY=9999;$maxX=0;$maxY=0
  for($y=0;$y -lt $bmp.Height;$y++){
    for($x=0;$x -lt $bmp.Width;$x++){
      $p=$bmp.GetPixel($x,$y)
      $m=[Math]::Max($p.R,[Math]::Max($p.G,$p.B))
      if($m -gt 5){ $t5++; if($x -lt $minX){$minX=$x}; if($x -gt $maxX){$maxX=$x}; if($y -lt $minY){$minY=$y}; if($y -gt $maxY){$maxY=$y} }
      if($m -gt 30){$t30++}
      if($m -gt 80){$t80++}
    }
  }
  Write-Output ("{0}: t5={1} t30={2} t80={3} bbox=({4},{5})-({6},{7})" -f $n,$t5,$t30,$t80,$minX,$minY,$maxX,$maxY)
  $bmp.Dispose()
}
