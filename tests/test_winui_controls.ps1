param([long]$WindowHandle, [string]$BaseUrl)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$root = [System.Windows.Automation.AutomationElement]::FromHandle([IntPtr]$WindowHandle)

function Find-Control([string]$Id) {
    $condition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::AutomationIdProperty, $Id)
    $root.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $condition)
}

function Wait-For([scriptblock]$Test, [string]$Message) {
    $deadline = [DateTime]::UtcNow.AddSeconds(12)
    do {
        $result = & $Test
        if ($result) { return $result }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    throw $Message
}

$baseline = Wait-For { Find-Control 'Baseline' } 'The baseline picker is missing'
$baseline.GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern).Expand()
$entries = Wait-For {
    $matches = $baseline.FindAll([System.Windows.Automation.TreeScope]::Descendants,
        [System.Windows.Automation.PropertyCondition]::new(
            [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
            [System.Windows.Automation.ControlType]::ListItem))
    if ($matches.Count -gt 1) {
        $matches[1]
    } else {
        $desktop = [System.Windows.Automation.AutomationElement]::RootElement
        $process = [System.Windows.Automation.PropertyCondition]::new(
            [System.Windows.Automation.AutomationElement]::ProcessIdProperty, $root.Current.ProcessId)
        foreach ($surface in $desktop.FindAll([System.Windows.Automation.TreeScope]::Children, $process)) {
            foreach ($entry in $surface.FindAll([System.Windows.Automation.TreeScope]::Descendants,
                [System.Windows.Automation.PropertyCondition]::new(
                    [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
                    [System.Windows.Automation.ControlType]::ListItem))) {
                if ($entry.Current.Name -match 'UTC .* findings$') { return $entry }
            }
        }
    }
} 'No earlier scan appeared in the baseline picker'
$entries.GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern).Select()
Wait-For { (Find-Control 'Changes').Current.Name -match 'fixed.*unverified' } 'Comparison did not render' | Out-Null

$filter = Wait-For { Find-Control 'Filter' } 'The findings filter is missing'
$filter.SetFocus()
$filter.GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue('fixture-no-match-8391')
Wait-For { (Find-Control 'Heading').Current.Name -match 'No matches|No findings' } 'Findings did not filter' | Out-Null

$address = Wait-For { Find-Control 'Address' } 'The address field is missing'
$address.GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue("$BaseUrl/slow.xml")
$run = Wait-For { Find-Control 'Run' } 'The run button is missing'
$run.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
Wait-For { (Find-Control 'Run').Current.Name -eq 'Cancel' } 'WinUI did not start a scan' | Out-Null
$run.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
Wait-For { (Find-Control 'Notice').Current.Name -eq 'Scan cancelled.' } 'WinUI did not cancel the scan' | Out-Null
