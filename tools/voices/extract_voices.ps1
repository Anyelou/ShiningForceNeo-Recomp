param(
  [Parameter(Mandatory)] [string]$source,    # your copy of the Japanese version: ISO image, folder, or its SFBGM.AFS
  [Parameter(Mandatory)] [string]$gameDir,   # the USA files (copied from your own disc)
  [Parameter(Mandatory)] [string]$outputDir, # voices_jp
  [ValidateSet("en", "es")] [string]$language = "en",
  [scriptblock]$onProgress = { param($f, $t) Write-Host ("[{0,3:N0} %] {1}" -f ($f * 100), $t) }
)
# Builds voices_jp\ (Japanese voices, sound of the videos and battle shouts) from your own copy of the Japanese version.
# Only reads the two copies of the game. The result comes from your disc: do not share it. Format: see VoicePack.cs.
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition ([IO.File]::ReadAllText((Join-Path $PSScriptRoot "VoicePack.cs"), [Text.Encoding]::UTF8))
$cb = [Action[double, string]] { param($f, $t) & $onProgress $f $t }
try { [Sfn.VoicePack]::Build($source, $gameDir, $outputDir, ($language -eq "es"), $cb) }
catch {
  $e = $_.Exception
  while ($e.InnerException) { $e = $e.InnerException }
  throw $e.Message
}
