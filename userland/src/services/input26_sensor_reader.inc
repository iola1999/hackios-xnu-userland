/*
 * The sensors' one reader. It sleeps in the kernel until a sensor has reported; while the panel is off the motion
 * sensors do not, and nothing here runs. At most 20 passes a second are made of the 130 reports. Part of
 * input26_service.c.
 */
#define SENSOR_PASS_US          50000

static struct {
	IOHIDEventSystemClientRef client;
	IOHIDServiceClientRef prox_service;
	bool mag;
} sensor_reader;

static void *
sensor_reader_run(__unused void *unused)
{
	uint32_t reports = 0;
	int device = -1;

	pthread_setname_np("annibale sensors");
	for (;;) {
		if (device < 0) {
			device = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
		}
		if ((device < 0 || ioctl(device, ANNIBALE_SENSORS_WAIT, &reports) != 0) && errno != EINTR) {
			usleep(5 * SENSOR_PASS_US);     /* no device, or a kernel that cannot wait: look now and then */
		}
		poll_motion();
		if (sensor_reader.mag) {
			input26_mag_poll();
		}
		poll_environment(sensor_reader.client, sensor_reader.prox_service);
		poll_thermal(sensor_reader.client);
		usleep(SENSOR_PASS_US);
	}
	return NULL;
}

static void
start_sensor_reader(IOHIDEventSystemClientRef client, IOHIDServiceClientRef prox_service, bool mag)
{
	pthread_t thread;
	int error;

	sensor_reader.client = client;
	sensor_reader.prox_service = prox_service;
	sensor_reader.mag = mag;
	error = pthread_create(&thread, NULL, sensor_reader_run, NULL);
	if (error != 0) {
		say("input26: no sensor reader: %s\n", strerror(error));
		return;
	}
	pthread_detach(thread);
}
