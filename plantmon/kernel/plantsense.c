/* plantsense.c: char dev, threaded IRQ handler, kfifo 256x16 B, hrtimer 1 Hz, I2C reads
 *
 * PLAN (not implemented yet). Owner: Quinn. Menu mechanisms A (char driver) + B (threaded IRQ).
 *
 * Contract: produces struct ps_sample (plantmon_uapi.h), 16 B each, flags copied unchanged.
 *
 * Data path, once per second:
 *  hrtimer 1 Hz   starts an ADS1115 single-shot conversion (soil moisture). Timer callbacks
 *                 run in atomic context and I2C can sleep, so the timer only queues the
 *                 kick (workqueue); it never touches I2C itself.
 *  ALERT/RDY IRQ  the ADS1115 pulls its ALERT/RDY pin when the conversion is done. Hard
 *                 handler only returns IRQ_WAKE_THREAD; the threaded handler does the I2C
 *                 read (allowed to sleep), stamps ts_ns, and pushes PS_MOISTURE. Why
 *                 threaded: the sample is timed by the hardware, not by a polling loop (B).
 *  BME280         read on the same tick: compensated temp -> PS_TEMP (milli-C), humidity
 *                 -> PS_HUMIDITY (milli-%RH).
 *  kfifo          256 records (~1 min at 3-4 records/s; DESIGN.md says ~3 min, recheck).
 *                 Full -> drop the oldest, count it, log KFIFO_OVERFLOW dropped=N
 *                 (rate-limited).
 *
 * Char device /dev/plantsense (A):
 *  read()   whole records only; a count that isn't a multiple of 16 -> -EINVAL. Blocks
 *           when empty unless O_NONBLOCK.
 *  poll()   POLLIN when the kfifo is non-empty; the sampler sleeps on this.
 *  open()   single reader (sampler); a second open -> -EBUSY.
 *  ioctl    TODO: plantmon_uapi.h still says TODO (cross-boundary, needs Larry's review).
 *           Candidates: get stats (dropped, adc_timeouts), set sample period.
 *
 * Failure handling (rows from DESIGN.md's failure table; the log tag must match exactly):
 *  ADS1115 silent      hrtimer fires again with no RDY IRQ, or -EIO/NACK -> retry once,
 *                      then skip that soil sample. ADC_TIMEOUT count=N, later ADC_RECOVERED.
 *  BME280 bad          chip id != 0x60, NACK, raw 0x80000 or impossible value -> skip T/H.
 *                      SENSOR_FAULT bme280 reason=nack|id|range
 *  I2C bus stuck       both devices fail on one tick -> try bus recovery.
 *                      I2C_BUS_STUCK, then I2C_RECOVERY ok|failed
 *  One sensor failing never stops the other from logging.
 *
 * Probe/remove: probe gets resources in order (i2c clients, gpio irq, kfifo, cdev,
 * hrtimer) with goto-cleanup on each failure; remove undoes them in reverse. Cancel the
 * hrtimer and free the irq before freeing the kfifo. The overlay (plantsense-overlay.dts)
 * describes the I2C addresses and the ALERT GPIO.
 *
 * TODO decide:
 *  - stamp ts_ns in the IRQ thread (closer to the hardware) or in the hrtimer?
 *  - one ADS1115 channel (one plant) or up to 4 (one per plant)? Ties to "User: TODO".
 *  - target board (Pi 4 / 5 / Zero 2 W): IRQ GPIO numbering differs on the Pi 5.
 *  - set PS_F_TIME_UNSYNCED here or in the sampler? (the kernel can't easily see NTP)
 *
 * Done when: module loads and unloads cleanly 100x, `cat /dev/plantsense | xxd` shows
 * 16 B records at 1 Hz, pulling the probe/BME280 gives the log lines above, and
 * /proc/interrupts shows the RDY IRQ counting at 1 Hz.
 */
