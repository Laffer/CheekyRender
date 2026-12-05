# CheekyRender WPF launcher

Run `./build.ps1` from the repository root, then start
`build/Release/CheekyRender.exe`. The same build command produces the UI,
`CheekyRender.Native.dll`, DXGI proxy, OpenXR host, and configured runtimes.
There is no separate controller executable or original-UI entry point.
The native DLL runs its settings/lifecycle message loop on a dedicated thread
inside the WPF process. Hidden Win32 adapter controls are retained internally
for existing handlers; they are not a second user interface. The dedicated
thread remains alive until native shutdown has finished.

The WPF window uses the same `%LOCALAPPDATA%/CheekyRender/settings.ini` as the
native launcher. The native controller loads/migrates the profile and writes a
complete, sanitized snapshot at startup. WPF sends edits (including atomic width/height pairs) through
WM_COPYDATA; the native INI parser, validation, persistence, and runtime publisher
handle every edit on the controller thread in the same process. WPF never replaces the INI file.
Native hotkeys, resolution probes, resets, and other saved updates are reflected
in the UI while an editor is not being used. NR geometry/preset edits also request
the same feature-history reset as the native controls.

The main sections follow the native launcher. Related selectors and checkboxes
share rows; main sliders remain full width. Color grading is a main-window collapsible section. AFW history
uses a WPF-owned popout. AFW options
appear with AFW mode. Weather tuning is removed. No original-UI links or migration
messages appear in the product UI. Dropdown selections and popup lists have
explicit dark templates with light text.

Source audit against the current native settings serializer and launcher:

- Retained native sliders use the native ranges/steps; high-detail car capacity
  is a 0..32 slider. OpenXR output scale and the ungrouped pitch editor are hidden;
  their existing configuration values are preserved.
- Recent controls include all six AFW thresholds, VRS geometry and SR matching,
  the motion-vector blur fix, and performance diagnostics.
- Fetch queries the headset and fills/saves both exact resolution fields. The
  fields commit together to avoid incomplete-pair validation resetting to 0 x 0.
  Render-scale changes update the fetched dimensions as a pair; the resulting
  resolution is displayed to the right of the slider.
- FG foveation is left of FG scale; periphery scale/method are the bottom row.
  The output section explains its automatic FG values. Camera is grouped into
  View, Stereo, and Seat position. The floating HUD has its own section.
- The runtime-status divider is draggable. Donate opens the specified Stripe
  and Ko-fi links; Reset All and Uninstall are on the right. Reset All confirms
  before invoking the native reset.
- Five persisted implementation fields remain hidden: configVersion, cached
  renderReferenceWidth/Height, INI-only cameraWriterTelemetry, and the derived
  dlssSrFeatherTransition flag. They remain owned/preserved by the native loader.
- Obsolete VRS radius editors and the nonexistent fgHostSelectionDelayMs editor
  are removed. Legacy VRS profiles migrate through the native loader.
- Mode labels match the native launcher, including AFW (PureDark), without
  experimental suffixes. Disabled/automatic FG and output controls follow the
  native mode rules. The DLSS-SR Match foveated rendering option displays and uses VRS center
  dimensions, preserving manual SR dimensions for when matching is unchecked.
  VRS roundness is rectangular while matching is enabled. Fetch is beside the
  resolution fields, and Peripheral DLAA sits directly above DLAA scale.
- Runtime status and session button states are queried from the controller rather
  than duplicating its changing control-ID enum. Start/stop/recenter, resolution,
  logs, camera/all/color resets, and uninstall retain native implementations.

Production builds are the validation gate. Runtime appearance, interaction, and
in-game behavior are validated by the user, per the repository's AGENTS.md.

Slider labels are initialized even when the loaded value is zero. Middle-region
expansion is displayed as 0..100%; zero skips the medium-detail band. Color grading
has its own Reset Color button. AFW runtime path is not exposed and always resolves
beside the extracted launcher. Normal runtime status omits the saved/running
diagnostics chatter; a pending restart notice is still shown when relevant.
New-profile/reset defaults are documented in docs/FH6_DLSSNR_INTEROP.md.
