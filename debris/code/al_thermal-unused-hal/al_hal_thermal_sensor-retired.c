/******************************************************************************
 ******************************************************************************/
void al_thermal_sensor_trim_set(
	struct al_thermal_sensor_handle *thermal_sensor_handle,
	unsigned int			trim)
{
	struct al_thermal_sensor_regs __iomem *regs;

	al_assert(thermal_sensor_handle);

	regs = thermal_sensor_handle->regs;

	al_reg_write32_masked(
		&regs->unit.static_config,
		THERMAL_SENSE_UNIT_STATIC_CONFIG_TRIM_MASK,
		trim << THERMAL_SENSE_UNIT_STATIC_CONFIG_TRIM_SHIFT);
}

/******************************************************************************
 ******************************************************************************/
void al_thermal_sensor_threshold_config(
	struct al_thermal_sensor_handle *thermal_sensor_handle,
	int				low_temp_threshold,
	int				high_temp_threshold)
{
	struct al_thermal_sensor_regs __iomem *regs;
	unsigned int low_threshold, high_threshold;

	al_assert(thermal_sensor_handle);

	low_threshold =
		(low_temp_threshold ==
		 AL_THERMAL_SENSOR_LOW_THRESHOLD_DISABLE) ?
		AL_THERMAL_SENSOR_MIN_THRESHOLD_VAL :
		(unsigned int)CELCIUS_TO_READOUT(low_temp_threshold,
				thermal_sensor_handle->offset,
				thermal_sensor_handle->multiplier);
	high_threshold =
		(high_temp_threshold ==
		 AL_THERMAL_SENSOR_HIGH_THRESHOLD_DISABLE) ?
		AL_THERMAL_SENSOR_MAX_THRESHOLD_VAL :
		(unsigned int)CELCIUS_TO_READOUT(high_temp_threshold,
				thermal_sensor_handle->offset,
				thermal_sensor_handle->multiplier);

	regs = thermal_sensor_handle->regs;

	al_reg_write32(
		&regs->unit.threshold_config,
		(low_threshold <<
		THERMAL_SENSE_UNIT_THRESHOLD_CONFIG_LOW_TEMP_THRESHOLD_SHIFT) |
		(high_threshold <<
		THERMAL_SENSE_UNIT_THRESHOLD_CONFIG_HIGH_TEMP_THRESHOLD_SHIFT));
}

/******************************************************************************
 ******************************************************************************/
void al_thermal_sensor_threshold_get(
	struct al_thermal_sensor_handle *thermal_sensor_handle,
	int				*low_temp_threshold,
	int				*high_temp_threshold)
{
	struct al_thermal_sensor_regs __iomem *regs;
	uint32_t threshold_config;
	unsigned int low_threshold;
	unsigned int high_threshold;
	int temp_threshold;

	al_assert(thermal_sensor_handle);

	regs = thermal_sensor_handle->regs;
	threshold_config = al_reg_read32(&regs->unit.threshold_config);

	low_threshold = AL_REG_FIELD_GET(threshold_config,
				THERMAL_SENSE_UNIT_THRESHOLD_CONFIG_LOW_TEMP_THRESHOLD_MASK,
				THERMAL_SENSE_UNIT_THRESHOLD_CONFIG_LOW_TEMP_THRESHOLD_SHIFT);
	if (low_threshold == AL_THERMAL_SENSOR_MIN_THRESHOLD_VAL)
		temp_threshold = AL_THERMAL_SENSOR_LOW_THRESHOLD_DISABLE;
	else
		temp_threshold = READOUT_TO_CELCIUS(low_threshold,
				thermal_sensor_handle->offset,
				thermal_sensor_handle->multiplier);

	if (low_temp_threshold != NULL)
		*low_temp_threshold = temp_threshold;

	high_threshold = AL_REG_FIELD_GET(threshold_config,
				THERMAL_SENSE_UNIT_THRESHOLD_CONFIG_HIGH_TEMP_THRESHOLD_MASK,
				THERMAL_SENSE_UNIT_THRESHOLD_CONFIG_HIGH_TEMP_THRESHOLD_SHIFT);
	if (high_threshold == AL_THERMAL_SENSOR_MAX_THRESHOLD_VAL)
		temp_threshold = AL_THERMAL_SENSOR_HIGH_THRESHOLD_DISABLE;
	else
		temp_threshold = READOUT_TO_CELCIUS(high_threshold,
				thermal_sensor_handle->offset,
				thermal_sensor_handle->multiplier);

	if (high_temp_threshold != NULL)
		*high_temp_threshold = temp_threshold;
}
/******************************************************************************
 ******************************************************************************/
void al_thermal_sensor_trigger_once(
	struct al_thermal_sensor_handle	*thermal_sensor_handle)
{
	struct al_thermal_sensor_regs __iomem *regs;

	al_assert(thermal_sensor_handle);

	regs = thermal_sensor_handle->regs;

	al_reg_write32(&regs->unit.dynamic_config,
		THERMAL_SENSE_UNIT_DYNAMIC_CONFIG_RUN_ONCE);
}

