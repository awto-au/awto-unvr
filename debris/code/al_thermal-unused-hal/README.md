# al_thermal: HAL functions with no caller (retired, #284 / #333)

- `al_hal_thermal_sensor-retired.c`: `trim_set`, `threshold_config`, `threshold_get`, `trigger_once` (cut from `modules/al_thermal/al_hal_thermal_sensor.c`, prototypes from the `.h`).
- `al_hal_pbs_utils-retired.c`: `al_pbs_dev_rev_id_get`, `_axi_timeout_set`, `_winit_access_en`, `_apb_mem_config_set` (prototypes + `struct al_pbs_apb_mem_config` from the `.h`). Kept: `al_pbs_dev_id_get`.
- Found by `scripts/find-dead-code.py --functions al_thermal`; no reference outside the module.
