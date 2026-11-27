param(
  [Parameter(Mandatory)] [string]$gameDir,   # folder with SFBGM.AFS (copied from your own disc)
  [Parameter(Mandatory)] [string]$outputDir, # receives video_NN.sfd
  [int]$first = 0,
  [int]$last = 25
)
# Extracts the game's 26 videos (entries 0-25 of SFBGM.AFS) as video_NN.sfd. Only reads the game files.
# Videos that already exist with the right size are kept, so it can be run again after an interruption.
$ErrorActionPreference = 'Stop'
$afs = Join-Path $gameDir 'SFBGM.AFS'
New-Item -ItemType Directory -Force $outputDir | Out-Null
$fs = [IO.File]::Open($afs, 'Open', 'Read', 'Read')
try {
  $br = New-Object IO.BinaryReader($fs)
  $magic = [Text.Encoding]::ASCII.GetString($br.ReadBytes(4))
  if ($magic -ne "AFS`0") { throw "SFBGM.AFS is not an AFS archive ($magic)" }
  $n = $br.ReadUInt32()
  $toc = @()
  for ($i = 0; $i -lt $n; $i++) { $toc += , @($br.ReadUInt32(), $br.ReadUInt32()) }
  $buf = New-Object byte[] (4MB)
  for ($i = $first; $i -le $last; $i++) {
    $off = [int64]$toc[$i][0]; $size = [int64]$toc[$i][1]
    $out = Join-Path $outputDir ('video_{0:D2}.sfd' -f $i)
    if ((Test-Path $out) -and (Get-Item $out).Length -eq $size) { continue }
    $fs.Position = $off
    $o = [IO.File]::Create("$out.partial")
    try {
      $left = $size
      while ($left -gt 0) {
        $k = [int][Math]::Min($left, $buf.Length)
        $r = $fs.Read($buf, 0, $k)
        if ($r -le 0) { throw "SFBGM.AFS is shorter than expected (video $i)" }
        $o.Write($buf, 0, $r); $left -= $r
      }
    } finally { $o.Close() }
    Move-Item -Force "$out.partial" $out
    Write-Host ('{0,2}: {1,10:N0} bytes -> {2}' -f $i, $size, $out)
  }
} finally { $fs.Close() }
