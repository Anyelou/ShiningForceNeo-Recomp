param(
  [Parameter(Mandatory)] [string]$gameDir,   # folder with DIRIMAGE.DAT and DIRINFO.BIN (copied from your own disc)
  [Parameter(Mandatory)] [string]$outputDir  # receives 0000.bin, 0001.bin... (one file per DIRIMAGE.DAT entry)
)
# Splits the game's DIRIMAGE.DAT into its entries, using the index in DIRINFO.BIN (u32 count at +8, then one
# 16-byte record per entry from +0x20: ..., offset, size). Only reads the game files. Entries that already exist with
# the right size are kept, so it can be run again after an interruption.
$ErrorActionPreference = 'Stop'
$info = [IO.File]::ReadAllBytes((Join-Path $gameDir "DIRINFO.BIN"))
$count = [BitConverter]::ToUInt32($info, 8)
if ($count -lt 1 -or 0x20 + 16 * $count -gt $info.Length) { throw "DIRINFO.BIN does not look right ($count entries)" }
New-Item -ItemType Directory -Force $outputDir | Out-Null
$fs = [IO.File]::Open((Join-Path $gameDir "DIRIMAGE.DAT"), 'Open', 'Read', 'Read')
try {
  $buf = New-Object byte[] (4MB)
  for ($i = 0; $i -lt $count; $i++) {
    $off = [int64][BitConverter]::ToUInt32($info, 0x20 + 16 * $i + 8)
    $size = [int64][BitConverter]::ToUInt32($info, 0x20 + 16 * $i + 12)
    $dst = Join-Path $outputDir ('{0:D4}.bin' -f $i)
    if ((Test-Path $dst) -and (Get-Item $dst).Length -eq $size) { continue }
    $fs.Position = $off
    $o = [IO.File]::Create("$dst.partial")
    try {
      $left = $size
      while ($left -gt 0) {
        $k = [int][Math]::Min($left, $buf.Length)
        $r = $fs.Read($buf, 0, $k)
        if ($r -le 0) { throw "DIRIMAGE.DAT is shorter than expected (entry $i)" }
        $o.Write($buf, 0, $r); $left -= $r
      }
    } finally { $o.Close() }
    Move-Item -Force "$dst.partial" $dst
  }
} finally { $fs.Close() }
"split_dirimage: $count entries in $outputDir"
