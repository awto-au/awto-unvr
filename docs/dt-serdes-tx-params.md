# DT binding: `serdes-tx-params` (#207)

Optional property on the al_eth 10G port node (`ethernet@fc200000`, matched by `port-id` == PCI slot).

## Owner node
- Port node, not a serdes node: the lane taps are a property of this board's port-to-cage trace, and this is the node al_eth already matches (`al_eth_mac_of_node()`).
- The SerDes node is a PHY provider (docs/dt-serdes-phy.md, #409), but the group is shared by lanes with different channels, so taps stay per port.

## Binding
```
serdes-tx-params = <amp tdu c-1 c+1 c+2 slew>;   /* six u32 cells */
```

| cell | field (`struct al_serdes_adv_tx_params`) | range | unit |
|---|---|---|---|
| 0 | `amp` | 1..7 (0 = not supported) | driver full-scale swing code |
| 1 | `total_driver_units` (tdu) | 0..255 | driver units, shared by amp and taps |
| 2 | `c_minus_1` | 0..255 | pre-cursor tap, driver units |
| 3 | `c_plus_1` | 0..255 | first post-cursor tap, driver units |
| 4 | `c_plus_2` | 0..255 | second post-cursor tap, driver units |
| 5 | `slew_rate` | 0..3 | slew code |

- Applies to media mode **optic** only (SFF-8431 host mask; board constant, never per module/OUI).
- DA keeps its compiled table and link training; a retimer mode has no table yet (no retimer fitted, #202).
- Absent or invalid (wrong length, out of range) -> compiled `optic_tx_params` (invalid logs a warning).
- Precedence in `al_eth_serdes_static_tx_params_set()`: sysfs `serdes_tx_*` override > DT > compiled table.
- Ignored when board params carry `dont_override_serdes` (`freeze-serdes-params`): unchanged semantics (#199). That property is not read from DT by Linux; it sets nothing.
- Current board value `<1 0x13 0 5 0 0>` equals the compiled table (no-op); `c+1 = 5` is provisional, not calibrated (#121, #196).

## Visibility
- Probe: one line `serdes tx taps: optic[dt|static] ...; da[...]; optic equals|DIFFERS from compiled table`.
- Each apply: `al_eth: applying serdes tx taps [src]: ...`.
- `/sys/kernel/debug/al_eth_<pci>/serdes_tx`: effective tables, source, mode, sysfs override state.

## U-Boot
- Read from `/soc/board-cfg/ethernet/port2` in the U-Boot DT (`al_serdes_10g.c` `tx_params_from_dt()`), same ranges as Linux; absent or invalid -> compiled `optic_tx_params`. Seeded equal to the table (no-op); `dt-drift` keeps the two DTs equal.

## dtschema (#15)
- No upstream binding exists for al_eth (`annapurna-labs,al-eth`); the property is reported as an unevaluated-property finding in `./dev.py dtbs-check` until a local schema is added.
- Local schema sketch: `serdes-tx-params: { $ref: /schemas/types.yaml#/definitions/uint32-array, minItems: 6, maxItems: 6 }`, cell 0 `minimum: 1, maximum: 7`, cell 5 `maximum: 3`, others `maximum: 255`.
