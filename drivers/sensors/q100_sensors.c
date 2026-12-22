// SPDX-License-Identifier: GPL-2.0
/*
 * UNIWA Q100 Sensor Drivers (Mainline Linux 7.3 / MT6789):
 *   1. MEMSIC MMC5603 (I2C1 @ 0x30, PID 0x10 or 0x12) — 3-axis Magnetometer
 *   2. Sensortek STK6A7x (I2C1 @ 0x48, PDT_ID 0xd2)   — Ambient Light & Proximity
 *   3. QST QMI8658C (SPI2 CS0, WHO_AM_I 0x05)         — 6-axis Accel + Gyro IMU
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/spi/spi.h>

/* ========================================================================
 * 1. MEMSIC MMC5603 3-axis Magnetometer (I2C1 @ 0x30)
 * ======================================================================== */
#define MMC5603_REG_XOUT0		0x00
#define MMC5603_REG_STATUS1		0x18
#define MMC5603_STATUS1_MEAS_M_DONE	BIT(6)
#define MMC5603_REG_CTRL0		0x1b
#define MMC5603_CTRL0_TM_M		BIT(0)
#define MMC5603_CTRL0_AUTO_SR		BIT(5)
#define MMC5603_REG_PRODUCT_ID		0x39

struct q100_mmc5603 {
	struct i2c_client *client;
	struct mutex lock;
};

static int mmc5603_measure(struct q100_mmc5603 *mmc, u8 *buf)
{
	int ret, i;

	ret = i2c_smbus_write_byte_data(mmc->client, MMC5603_REG_CTRL0,
					MMC5603_CTRL0_TM_M | MMC5603_CTRL0_AUTO_SR);
	if (ret)
		return ret;

	for (i = 0; i < 10; i++) {
		usleep_range(5000, 6000);
		ret = i2c_smbus_read_byte_data(mmc->client, MMC5603_REG_STATUS1);
		if (ret < 0)
			return ret;
		if (ret & MMC5603_STATUS1_MEAS_M_DONE)
			break;
	}
	if (i == 10)
		return -ETIMEDOUT;

	ret = i2c_smbus_read_i2c_block_data(mmc->client, MMC5603_REG_XOUT0, 6, buf);
	if (ret < 0)
		return ret;
	return ret == 6 ? 0 : -EIO;
}

static int mmc5603_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct q100_mmc5603 *mmc = iio_priv(indio_dev);
	u8 buf[6];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&mmc->lock);
		ret = mmc5603_measure(mmc, buf);
		mutex_unlock(&mmc->lock);
		if (ret)
			return ret;
		*val = (int)((buf[chan->address * 2] << 8) |
			     buf[chan->address * 2 + 1]) - 32768;
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 0;
		*val2 = 976562; /* 1 / 1024 Gauss per LSB */
		return IIO_VAL_INT_PLUS_NANO;
	default:
		return -EINVAL;
	}
}

static const struct iio_info mmc5603_iio_info = {
	.read_raw = mmc5603_read_raw,
};

#define MMC5603_CHAN(axis, idx) { \
	.type = IIO_MAGN, \
	.modified = 1, \
	.channel2 = IIO_MOD_##axis, \
	.address = (idx), \
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE), \
}

static const struct iio_chan_spec mmc5603_channels[] = {
	MMC5603_CHAN(X, 0),
	MMC5603_CHAN(Y, 1),
	MMC5603_CHAN(Z, 2),
};

static int mmc5603_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct q100_mmc5603 *mmc;
	int pid;

	pid = i2c_smbus_read_byte_data(client, MMC5603_REG_PRODUCT_ID);
	if (pid < 0)
		return dev_err_probe(dev, pid, "mmc5603 no response\n");
	if (pid != 0x10 && pid != 0x12)
		return dev_err_probe(dev, -ENODEV, "unexpected mmc5603 pid 0x%02x\n", pid);

	indio_dev = devm_iio_device_alloc(dev, sizeof(*mmc));
	if (!indio_dev)
		return -ENOMEM;

	mmc = iio_priv(indio_dev);
	mmc->client = client;
	mutex_init(&mmc->lock);

	indio_dev->name = "mmc5603";
	indio_dev->info = &mmc5603_iio_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = mmc5603_channels;
	indio_dev->num_channels = ARRAY_SIZE(mmc5603_channels);

	dev_info(dev, "MEMSIC MMC5603 magnetometer ready (pid=0x%02x)\n", pid);
	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id mmc5603_of_match[] = {
	{ .compatible = "memsic,mmc5603" },
	{ }
};
MODULE_DEVICE_TABLE(of, mmc5603_of_match);

static const struct i2c_device_id mmc5603_id[] = {
	{ "mmc5603", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mmc5603_id);

static struct i2c_driver mmc5603_driver = {
	.driver = {
		.name = "q100-mmc5603",
		.of_match_table = mmc5603_of_match,
	},
	.probe = mmc5603_probe,
	.id_table = mmc5603_id,
};

/* ========================================================================
 * 2. Sensortek STK6A7x Ambient Light + Proximity Sensor (I2C1 @ 0x48)
 * ======================================================================== */
#define STK6A7X_REG_STATE	0x00
#define STK6A7X_STATE_EN_PS	BIT(0)
#define STK6A7X_STATE_EN_ALS	BIT(1)
#define STK6A7X_REG_FLAG	0x10
#define STK6A7X_REG_DATA1_PS	0x11
#define STK6A7X_REG_DATA1_ALS	0x13
#define STK6A7X_REG_PDT_ID	0x3e

struct q100_stk6a7x {
	struct i2c_client *client;
	struct mutex lock;
};

static int stk6a7x_read_u16_be(struct i2c_client *c, u8 reg)
{
	u8 buf[2];
	int ret;

	ret = i2c_smbus_read_i2c_block_data(c, reg, 2, buf);
	if (ret < 0)
		return ret;
	if (ret != 2)
		return -EIO;
	return (buf[0] << 8) | buf[1];
}

static int stk6a7x_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct q100_stk6a7x *st = iio_priv(indio_dev);
	int ret;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	mutex_lock(&st->lock);
	if (chan->type == IIO_PROXIMITY)
		ret = stk6a7x_read_u16_be(st->client, STK6A7X_REG_DATA1_PS);
	else if (chan->type == IIO_LIGHT)
		ret = stk6a7x_read_u16_be(st->client, STK6A7X_REG_DATA1_ALS);
	else
		ret = -EINVAL;
	mutex_unlock(&st->lock);

	if (ret < 0)
		return ret;
	*val = ret;
	return IIO_VAL_INT;
}

static const struct iio_info stk6a7x_iio_info = {
	.read_raw = stk6a7x_read_raw,
};

static const struct iio_chan_spec stk6a7x_channels[] = {
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_PROXIMITY,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static int stk6a7x_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct q100_stk6a7x *st;
	int pid, ret;

	pid = i2c_smbus_read_byte_data(client, STK6A7X_REG_PDT_ID);
	if (pid < 0)
		return dev_err_probe(dev, pid, "stk6a7x no response\n");

	/* Enable continuous ALS + PS measurements */
	ret = i2c_smbus_write_byte_data(client, STK6A7X_REG_STATE,
					STK6A7X_STATE_EN_PS | STK6A7X_STATE_EN_ALS);
	if (ret)
		return ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*st));
	if (!indio_dev)
		return -ENOMEM;

	st = iio_priv(indio_dev);
	st->client = client;
	mutex_init(&st->lock);

	indio_dev->name = "stk6a7x";
	indio_dev->info = &stk6a7x_iio_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = stk6a7x_channels;
	indio_dev->num_channels = ARRAY_SIZE(stk6a7x_channels);

	dev_info(dev, "Sensortek STK6A7x ALS+PS sensor ready (pdt_id=0x%02x)\n", pid);
	return devm_iio_device_register(dev, indio_dev);
}

static void stk6a7x_remove(struct i2c_client *client)
{
	i2c_smbus_write_byte_data(client, STK6A7X_REG_STATE, 0x00);
}

static const struct of_device_id stk6a7x_of_match[] = {
	{ .compatible = "sensortek,stk6a7x" },
	{ }
};
MODULE_DEVICE_TABLE(of, stk6a7x_of_match);

static const struct i2c_device_id stk6a7x_id[] = {
	{ "stk6a7x", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, stk6a7x_id);

static struct i2c_driver stk6a7x_driver = {
	.driver = {
		.name = "q100-stk6a7x",
		.of_match_table = stk6a7x_of_match,
	},
	.probe = stk6a7x_probe,
	.remove = stk6a7x_remove,
	.id_table = stk6a7x_id,
};

/* ========================================================================
 * 3. QST QMI8658C 6-axis Accelerometer + Gyroscope (SPI2 CS0)
 * ======================================================================== */
#define QMI8658_REG_WHO_AM_I	0x00
#define QMI8658_WHO_AM_I_VAL	0x05
#define QMI8658_REG_REVISION	0x01
#define QMI8658_REG_CTRL1	0x02
#define QMI8658_REG_CTRL2	0x03
#define QMI8658_REG_CTRL3	0x04
#define QMI8658_REG_CTRL7	0x08
#define QMI8658_REG_AX_L	0x35
#define QMI8658_REG_GX_L	0x3b
#define QMI8658_REG_RESET	0x60

struct q100_qmi8658 {
	struct spi_device *spi;
	struct mutex lock;
};

static int qmi8658_read_regs(struct spi_device *spi, u8 reg, u8 *buf, size_t len)
{
	u8 tx[16] = { 0 };
	u8 rx[16] = { 0 };
	struct spi_transfer xfer = {
		.tx_buf = tx,
		.rx_buf = rx,
		.len = len + 1,
	};
	int ret;

	if (len + 1 > sizeof(tx))
		return -EINVAL;
	tx[0] = reg | 0x80;
	ret = spi_sync_transfer(spi, &xfer, 1);
	if (ret)
		return ret;
	memcpy(buf, rx + 1, len);
	return 0;
}

static int qmi8658_write_reg(struct spi_device *spi, u8 reg, u8 val)
{
	u8 tx[2] = { reg & 0x7f, val };
	u8 rx[2] = { 0 };
	struct spi_transfer xfer = {
		.tx_buf = tx,
		.rx_buf = rx,
		.len = 2,
	};
	return spi_sync_transfer(spi, &xfer, 1);
}

static int qmi8658_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct q100_qmi8658 *qmi = iio_priv(indio_dev);
	u8 buf[2];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&qmi->lock);
		ret = qmi8658_read_regs(qmi->spi, chan->address, buf, 2);
		mutex_unlock(&qmi->lock);
		if (ret)
			return ret;
		*val = (s16)((buf[1] << 8) | buf[0]);
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		if (chan->type == IIO_ACCEL) {
			/* ±8g => 4096 LSB/g => 9.80665 / 4096 = 0.002394202 m/s^2 per LSB */
			*val = 0;
			*val2 = 2394202;
			return IIO_VAL_INT_PLUS_NANO;
		}
		if (chan->type == IIO_ANGL_VEL) {
			/* ±512 dps => 64 LSB/dps => (pi/180)/64 = 0.000272708 rad/s per LSB */
			*val = 0;
			*val2 = 272708;
			return IIO_VAL_INT_PLUS_NANO;
		}
		return -EINVAL;
	default:
		return -EINVAL;
	}
}

static const struct iio_info qmi8658_iio_info = {
	.read_raw = qmi8658_read_raw,
};

#define QMI8658_CHAN(ctype, axis, reg) { \
	.type = (ctype), \
	.modified = 1, \
	.channel2 = IIO_MOD_##axis, \
	.address = (reg), \
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE), \
}

static const struct iio_chan_spec qmi8658_channels[] = {
	QMI8658_CHAN(IIO_ACCEL,    X, QMI8658_REG_AX_L + 0),
	QMI8658_CHAN(IIO_ACCEL,    Y, QMI8658_REG_AX_L + 2),
	QMI8658_CHAN(IIO_ACCEL,    Z, QMI8658_REG_AX_L + 4),
	QMI8658_CHAN(IIO_ANGL_VEL, X, QMI8658_REG_GX_L + 0),
	QMI8658_CHAN(IIO_ANGL_VEL, Y, QMI8658_REG_GX_L + 2),
	QMI8658_CHAN(IIO_ANGL_VEL, Z, QMI8658_REG_GX_L + 4),
};

static int qmi8658_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct iio_dev *indio_dev;
	struct q100_qmi8658 *qmi;
	u8 who = 0, rev = 0, regs[10] = { 0 };
	static const u32 modes[] = {
		SPI_MODE_3,
		SPI_MODE_0,
		SPI_MODE_3 | SPI_LSB_FIRST,
		SPI_MODE_0 | SPI_LSB_FIRST,
	};
	int ret, m;

	spi->bits_per_word = 8;
	spi->max_speed_hz = 1000000;

	/* Probe native SPI bit-order / CPOL-CPHA before writing anything */
	for (m = 0; m < ARRAY_SIZE(modes); m++) {
		spi->mode = modes[m];
		ret = spi_setup(spi);
		if (ret)
			continue;
		who = 0;
		rev = 0;
		qmi8658_read_regs(spi, QMI8658_REG_WHO_AM_I, &who, 1);
		qmi8658_read_regs(spi, QMI8658_REG_REVISION, &rev, 1);
		dev_info(dev, "qmi8658 probe mode=0x%x: who=0x%02x rev=0x%02x\n",
			 modes[m], who, rev);
		if (who == QMI8658_WHO_AM_I_VAL)
			break;
	}
	if (who != QMI8658_WHO_AM_I_VAL)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected qmi8658 who_am_i=0x%02x (rev=0x%02x)\n",
				     who, rev);

	/* CTRL1: 4-wire SPI (SIM=0), auto-increment (ADDR_AI=1=0x40), preserve BE bit */
	qmi8658_read_regs(spi, QMI8658_REG_CTRL1, regs, 1);
	dev_info(dev, "qmi8658 initial CTRL1=0x%02x\n", regs[0]);
	qmi8658_write_reg(spi, QMI8658_REG_CTRL1, (regs[0] & 0x20) | 0x40);
	usleep_range(2000, 3000);

	/* CTRL2: Accel ±8g (0x20), ODR ~235 Hz (0x05) */
	qmi8658_write_reg(spi, QMI8658_REG_CTRL2, 0x25);
	/* CTRL3: Gyro ±512 dps (0x50), ODR ~235 Hz (0x05) */
	qmi8658_write_reg(spi, QMI8658_REG_CTRL3, 0x55);
	/* CTRL7: Enable Accel (bit 0) + Gyro (bit 1) */
	qmi8658_write_reg(spi, QMI8658_REG_CTRL7, 0x03);
	msleep(60);
	qmi8658_read_regs(spi, QMI8658_REG_WHO_AM_I, regs, 10);
	dev_info(dev, "qmi8658 post-init regs[0..9]: %*ph\n", 10, regs);

	indio_dev = devm_iio_device_alloc(dev, sizeof(*qmi));
	if (!indio_dev)
		return -ENOMEM;

	qmi = iio_priv(indio_dev);
	qmi->spi = spi;
	mutex_init(&qmi->lock);

	indio_dev->name = "qmi8658";
	indio_dev->info = &qmi8658_iio_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = qmi8658_channels;
	indio_dev->num_channels = ARRAY_SIZE(qmi8658_channels);

	dev_info(dev, "QST QMI8658 6-axis IMU ready on SPI (who=0x%02x rev=0x%02x)\n",
		 who, rev);
	return devm_iio_device_register(dev, indio_dev);
}

static void qmi8658_remove(struct spi_device *spi)
{
	qmi8658_write_reg(spi, QMI8658_REG_CTRL7, 0x00);
}

static const struct of_device_id qmi8658_of_match[] = {
	{ .compatible = "qst,qmi8658" },
	{ }
};
MODULE_DEVICE_TABLE(of, qmi8658_of_match);

static const struct spi_device_id qmi8658_id[] = {
	{ "qmi8658", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, qmi8658_id);

static struct spi_driver qmi8658_driver = {
	.driver = {
		.name = "q100-qmi8658",
		.of_match_table = qmi8658_of_match,
	},
	.probe = qmi8658_probe,
	.remove = qmi8658_remove,
	.id_table = qmi8658_id,
};

static int __init q100_sensors_init(void)
{
	int ret;

	ret = i2c_add_driver(&mmc5603_driver);
	if (ret)
		return ret;
	ret = i2c_add_driver(&stk6a7x_driver);
	if (ret) {
		i2c_del_driver(&mmc5603_driver);
		return ret;
	}
	ret = spi_register_driver(&qmi8658_driver);
	if (ret) {
		i2c_del_driver(&stk6a7x_driver);
		i2c_del_driver(&mmc5603_driver);
		return ret;
	}
	return 0;
}

static void __exit q100_sensors_exit(void)
{
	spi_unregister_driver(&qmi8658_driver);
	i2c_del_driver(&stk6a7x_driver);
	i2c_del_driver(&mmc5603_driver);
}

module_init(q100_sensors_init);
module_exit(q100_sensors_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("UNIWA Q100 IIO sensors (MMC5603, STK6A7x, QMI8658)");
