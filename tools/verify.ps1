param(
    [string]$Compiler = 'E:\Microchip\xc32\v6.0\bin\xc32-gcc.exe',
    [string]$Dfp = 'E:\Microchip\MPLABX\v6.35\packs\Microchip\SAME51_DFP\3.9.267',
    [string]$Cmsis = 'E:\Microchip\MPLABX\v6.35\packs\arm\CMSIS\5.4.0',
    [string]$MainBoardDfp
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
foreach ($requiredPath in @($Compiler, $Dfp, $Cmsis)) {
    if (!(Test-Path -LiteralPath $requiredPath)) { throw "Missing tool/dependency: $requiredPath" }
}
$Dfp = $Dfp.Replace('\', '/')
$Cmsis = $Cmsis.Replace('\', '/')
$common = @("-I$Cmsis/CMSIS/Core/Include", '-Iinc', '-std=c99',
    '-Wall', '-Wextra', '-Werror', '-g', '-O0', '-fno-common')
$nano = @('-mprocessor=ATSAME51J20A', "-mdfp=$Dfp")
Push-Location $projectRoot
try {
    & $Compiler @common @nano '-fsyntax-only' 'tests/routing_checks.c'
    if ($LASTEXITCODE -ne 0) { throw 'Nano routing checks failed' }
    Write-Output 'PASS: Nano routing checks'
    foreach ($mode in 0..3) {
        $outputDir = "build/verification/mode$mode"
        New-Item -ItemType Directory -Force -Path $outputDir | Out-Null
        $objects = @()
        foreach ($source in @('clock', 'uart', 'systick', 'led', 'main', 'spi',
                              'millis', 'qspi', 'shift595', 'test')) {
            $objectPath = "$outputDir/$source.o"
            & $Compiler @common @nano "-DAPP_TEST_MODE=$mode" '-c' "src/$source.c" '-o' $objectPath
            if ($LASTEXITCODE -ne 0) { throw "Compilation failed: mode $mode, $source" }
            $objects += $objectPath
        }
        $elfPath = "$outputDir/ChipYourLuckSpi.elf"
        & $Compiler @nano @objects '-o' $elfPath "-Wl,-Map=$outputDir/ChipYourLuckSpi.map"
        if ($LASTEXITCODE -ne 0) { throw "Link failed for mode $mode" }
        Write-Output "PASS: mode $mode strict compile and ELF link"
    }
    if ($MainBoardDfp) {
        if (!(Test-Path -LiteralPath $MainBoardDfp)) { throw "Missing SAMD51 DFP: $MainBoardDfp" }
        # The recent SAMD51 pack nests its XC32 device support in samd51a.
        $familyDir = Join-Path $MainBoardDfp 'samd51a'
        if (Test-Path -LiteralPath $familyDir) { $MainBoardDfp = $familyDir }
        $MainBoardDfp = $MainBoardDfp.Replace('\', '/')
        & $Compiler @common '-mprocessor=ATSAMD51N20A' "-mdfp=$MainBoardDfp" `
            '-DCHECK_MAIN_BOARD' '-fsyntax-only' 'tests/routing_checks.c'
        if ($LASTEXITCODE -ne 0) { throw 'ATSAMD51N20A routing checks failed' }
        Write-Output 'PASS: ATSAMD51N20A planned routing checks'
    }
} finally {
    Pop-Location
}
