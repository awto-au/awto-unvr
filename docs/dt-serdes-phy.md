# SerDes as a generic PHY provider (#409)

`modules/al_serdes_phy/` -> `al_serdes_phy.ko`; al_eth consumes it through the PHY framework.

## Binding
```
serdes: serdes@fd8c0000 { compatible = "annapurna-labs,al-serdes"; #phy-cells = <2>; };
ethernet@fc200000 { phys = <&serdes 3 0>; phy-names = "serdes"; };   /* group, lane */
```
- Cells: group 0..3, lane 0..3 -> 16 PHYs from one platform device.
- Group is shared by its lanes; lane taps stay on the port node (`serdes-tx-params`, docs/dt-serdes-tx-params.md).
- RGMII port has no `phys`: `al_eth_serdes_init()` returns -ENODEV silently.
- DT lane vs board-params `serdes-grp`/`serdes-lane` mismatch: warn, DT wins.

## Provider ops
- `phy_init`: checks the group HAL object exists.
- `phy_set_mode_ext(PHY_MODE_ETHERNET, ...)`: SGMII/1000BASEX -> HAL `mode_set_sgmii`; 10GBASER/25GBASER -> `mode_set_kr`. Group-wide, once per distinct mode (unchanged semantics).
- `phy_validate`: same mode set.
- No power ops: the HAL has no per-lane power verb that al_eth used.

## Not in the generic API (exported helpers, `al_serdes_phy.h`)
- `al_serdes_phy_obj()`: HAL vtable for lane tx/rx params and eq metrics (`al_init_eth_lm.c`, sysfs, debugfs).
- `al_serdes_phy_group_lock/unlock()`: group mutex shared with the KR PCS window (#310).
- `phy_configure_opts` has no SerDes tap/eq member; tuning stays HAL-direct behind these.

## Module layout
- `al_serdes_phy.ko`: `al_serdes_phy_main.c` + HSSP HAL + `al_serdes.c` + `alpine_serdes.c` (group state, thermal cb).
- `al_serdes.h`, `al_hal_serdes_interface.h`, `al_serdes_phy.h` live in `modules/al_hal/`, linked from both modules.
- al_eth imports the exports, so depmod pulls the provider in; `-EPROBE_DEFER` if it has not bound.
- Needs `CONFIG_GENERIC_PHY` (checked in `build-linux-fedora.py`).
- Host test: `tests/test_al_serdes.py` builds the real glue + HSSP HAL.
