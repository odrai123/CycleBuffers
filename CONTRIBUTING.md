# Contributing

Pull requests are welcome.

## General requirements

- Please make changes on a fork/branch and submit them as a pull request.
- Existing Cycle Buffers behaviour should remain the default unless otherwise agreed.
- New experimental or heuristic features should be opt-in.
- Avoid introducing per-tick scanning or other expensive processing where possible.
- Changes should support dedicated servers.
- Please preserve compatibility with existing manufacturer, fluid/gas and generator behaviour.

## Manifold detection

For manifold detection specifically:

- Keep detection logic separate from the core Cycle Buffers implementation.
- Detection should only decide whether Cycle Buffers applies to a machine.
- Do not duplicate the existing buffer calculation/application logic.
- When manifold detection is disabled, behaviour should be identical to the current release.
- Detection is heuristic and should be presented as an advanced/experimental feature.
