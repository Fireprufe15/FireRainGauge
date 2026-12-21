"""ZHA Quirk v2 for FireRainGauge ESP32-C6 Zigbee Rain Gauge."""

from zigpy.quirks.v2 import (
    QuirkBuilder,
    SensorDeviceClass,
    SensorStateClass,
    homeassistant,
)
from zigpy.zcl.clusters.general import AnalogInput

(
    QuirkBuilder("FireRainGauge", "ESP32C6-RainGauge")
    .prevent_default_entity_creation(
        endpoint_id=1,
        cluster_id=AnalogInput.cluster_id,
    )
    .sensor(
        attribute_name="present_value",
        cluster_id=AnalogInput.cluster_id,
        endpoint_id=1,
        unit=homeassistant.UnitOfPrecipitationDepth.MILLIMETERS,
        device_class=SensorDeviceClass.PRECIPITATION,
        state_class=SensorStateClass.TOTAL_INCREASING,
        translation_key="cumulative_rain",
        fallback_name="Cumulative Rain",
    )
    .add_to_registry()
)
