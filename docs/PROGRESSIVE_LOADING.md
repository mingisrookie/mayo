# Progressive CAD loading in this fork

The current implementation, configuration, diagnostics and verification contract
are documented in [First-open STEP geometry previews](../doc/progressive_step_loading.md).
That document also distinguishes the progressive.7 source changes from pending
release qualification and performance measurements.

For Windows testing, its
[local measurement guide](../doc/progressive_step_loading.md#measuring-a-private-model-on-the-users-windows-machine)
covers `Measure-Mayo.ps1`, cold loading, optional `-WarmReopen`, STEP hotspots and
interaction/redraw summaries. The
[readiness boundaries](../doc/progressive_step_loading.md#state-readiness-and-rendered-frame-readiness)
explain the difference between first visibility, complete model state and an
observed final frame.

This file remains a compatibility entry point for existing links. Cache limits,
ownership rules and version-specific behavior are maintained in the linked
document so they have one authoritative description.
