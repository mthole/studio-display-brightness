# Pester 5. Load only the named definitions. Never dot-source an installer.
BeforeAll {
    function Get-TestFunctions([string]$File, [string[]]$Names) {
        $path = Join-Path $PSScriptRoot "..\$File"
        $ast = [System.Management.Automation.Language.Parser]::ParseFile($path, [ref]$null, [ref]$null)
        $definitions = $ast.FindAll({
            param($node)
            $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -in $Names
        }, $false)
        if ($definitions.Count -ne $Names.Count) { throw "Missing test functions in $File" }
        [scriptblock]::Create(($definitions.Extent.Text -join [Environment]::NewLine))
    }
    . (Get-TestFunctions 'scripts\light-sensor.ps1' @('Install-Forced'))
    . (Get-TestFunctions 'driver\uninstall-dev.ps1' @('Get-OriginalBrightness', 'Test-SbppRemovalComplete'))
    . (Get-TestFunctions 'scripts\install-relay.ps1' @('Get-VerifiedRelayVersion'))

    # No native implementations in the test session, even if a mock is missing.
    function Invoke-SensorUpdate($path) { throw 'Unexpected sensor update' }
    function Get-SbppMonitors { throw 'Unexpected monitor query' }
    function Get-SbppPackages { throw 'Unexpected package query' }
    function Test-SbppStack($m) { throw 'Unexpected stack query' }
    function Get-RelayVersion($Path) { throw 'Unexpected version query' }
}

Describe 'Light sensor binding' {
    It 'returns a single Boolean when the native result is <okValue>' -ForEach @(
        @{ okValue = $true }, @{ okValue = $false }
    ) {
        $AlsHwId = 'test'
        Mock Test-Path { $true }
        Mock Invoke-SensorUpdate { [pscustomobject]@{ Ok = $okValue; Error = 0; Reboot = $true } }
        $output = Install-Forced 'test.inf'
        $output.GetType() | Should -Be ([bool])
        $output | Should -Be $okValue
        $script:needsReboot | Should -BeTrue
        Should -Invoke Invoke-SensorUpdate -Times 1 -Exactly
    }
}

Describe 'Driver removal' {
    BeforeEach {
        $serviceKey = 'test-service'
        $state = @{ Monitors = @([pscustomobject]@{ Id = 'one'; Brightness = 0 }) }
        $before = @([pscustomobject]@{ Id = 'one'; Brightness = 3 })
        $cleanLegacyValue = $true
        $monitor = [pscustomobject]@{ Id = 'one'; Brightness = 0; Present = $true; Lower = @(); Upper = @() }
        Mock Get-SbppPackages {}
        Mock Get-SbppMonitors { $monitor }
        Mock Test-SbppStack { $false }
        Mock Test-Path { $false }
        Mock Get-CimInstance {}
    }

    It 'preserves a recorded zero and accepts verified removal' {
        Get-OriginalBrightness $monitor | Should -Be 0
        Test-SbppRemovalComplete | Should -BeTrue
    }
    It 'clears only legacy 3 during active cleanup' {
        $state.Monitors = @()
        Get-OriginalBrightness $monitor | Should -BeNullOrEmpty
        $cleanLegacyValue = $false
        Get-OriginalBrightness $monitor | Should -Be 3
        $cleanLegacyValue = $true
        $before[0].Brightness = 2
        Get-OriginalBrightness $monitor | Should -Be 2
    }
    It 'rejects a remaining package' {
        Mock Get-SbppPackages { 'oem1.inf' }
        { Test-SbppRemovalComplete } | Should -Throw '*driver store*'
    }
    It 'rejects a registered filter even on an absent monitor' {
        $monitor.Present = $false
        $monitor.Lower = @('SbppMonFilter')
        { Test-SbppRemovalComplete } | Should -Throw '*still registered*'
    }
    It 'rejects a loaded filter' {
        Mock Test-SbppStack { $true }
        { Test-SbppRemovalComplete } | Should -Throw '*still loaded*'
    }
    It 'rejects unrestored brightness' {
        $monitor.Brightness = 3
        { Test-SbppRemovalComplete } | Should -Throw '*not restored*'
    }
    It 'waits for service removal' {
        Mock Get-CimInstance { 'driver' }
        Test-SbppRemovalComplete | Should -BeFalse
    }
}

Describe 'Staged relay verification' {
    BeforeEach {
        Mock Get-RelayVersion { [version]'0.5.0.0' }
        Mock Get-FileHash { @{ Hash = 'abc' } }
    }
    It 'accepts 0.5 with the expected hash' {
        Get-VerifiedRelayVersion 'test.exe' 'abc' | Should -Be ([version]'0.5.0.0')
    }
    It 'rejects a legacy binary' {
        Mock Get-RelayVersion { [version]'0.4.0.0' }
        { Get-VerifiedRelayVersion 'test.exe' 'abc' } | Should -Throw '*verification*'
    }
    It 'rejects a changed binary' {
        { Get-VerifiedRelayVersion 'test.exe' 'xyz' } | Should -Throw '*verification*'
    }
}
