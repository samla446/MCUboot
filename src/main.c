#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/printk.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/crc.h>
#include <string.h>
#include <zephyr/sys/ring_buffer.h>

#define RBUF_SIZE 4096

static uint8_t rbuf_data[RBUF_SIZE];
static struct ring_buf rbuf;
static bool uart_overrun;

#define LED0_NODE DT_ALIAS(led0)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED0_NODE, gpios);

static const struct device *const console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

#define APP_TAG "A"
#define SLOT1_IMG_OFF  0x2000
#define SECTOR_SIZE    8192

static void uart_isr(const struct device *dev, void *user_data)
{
	uint8_t b;

	uart_irq_update(dev);

	if (uart_irq_rx_ready(dev) <= 0) {
		return;
	}

	/* 读空 FIFO */
	while (uart_fifo_read(dev, &b, 1) == 1) {
		if (ring_buf_put(&rbuf, &b, 1) != 1) {
			uart_overrun = true;
		}
	}
}

/*从slot的off偏移处读32字节，然后打印*/
static void dump_slot1(uint32_t off){
	const struct flash_area *fa;
	uint8_t buf[32];
	
	int rc = flash_area_open(PARTITION_ID(slot1_partition), &fa);
	if (rc < 0) {
		printk("flash_area_open() failed: %d\n", rc);
		return;
	}
	rc = flash_area_read(fa, off, buf, sizeof(buf));
	flash_area_close(fa);
	if (rc < 0) {
		printk("flash_area_read() failed: %d\n", rc);
		return;
	}
	printk("slot @0x%04x: ", off);
	for (int i = 0; i < (int)sizeof(buf); i++) {
		printk("%02x ", buf[i]);
	}
	printk("\n");
	uint32_t magic = buf[0] | (buf[1] << 8) | (buf[2] << 16) | (buf[3] << 24);
	printk("magic = 0x%08x\n", magic);
}

/* 打印 n 个字节，十六进制 */
static void dump_hex(const char *tag, const uint8_t *b, size_t n)
{
	printk("%s:", tag);
	for (int i = 0; i < (int)n; i++) {
		printk(" %02x", b[i]);
	}
	printk("\n");
}

/* ================= 串口收固件包 ================= */

#define IMG_MAGIC 0x31475055u   /* 'U' 'P' 'G' '1' 按小端读出来的值 */
#define IMG_MAX   (32 * 1024)

static uint8_t img_buf[IMG_MAX];

/* 等一个字节，超时返回 -1 */
static int wait_byte(uint32_t timeout_ms)
{
	uint8_t b;
	int64_t start = k_uptime_get();

	while (k_uptime_get() - start < (int64_t)timeout_ms) {
		if (ring_buf_get(&rbuf, &b, 1) == 1) {
			return b;
		}
		k_msleep(1);   /* 让出 CPU，给 ISR 机会 */
	}
	return -1;
}

/* 精确读 len 个字节 */
static int read_exact(uint8_t *dst, uint32_t len, uint32_t byte_timeout_ms)
{
	for (uint32_t i = 0; i < len; i++) {
		int c = wait_byte(byte_timeout_ms);

		if (c < 0) {
			return -1;
		}
		dst[i] = (uint8_t)c;
	}
	return 0;
}

/* 在字节流里搜寻 magic，顺手跳过按 's' 时残留的回车/换行 */
static bool read_header(uint32_t *len, uint32_t *crc)
{
	uint32_t window = 0;
	int64_t start = k_uptime_get();
	printk("[s] waiting for header (30s) ...\n");

	while (k_uptime_get() - start < 30000) {
		int c = wait_byte(100);

		if (c < 0) {
			continue;
		}
		window = (window >> 8) | ((uint32_t)c << 24);
		if (window == IMG_MAGIC) {
			uint8_t tmp[8];

			if (read_exact(tmp, sizeof(tmp), 3000) < 0) {
				return false;
			}
			memcpy(len, &tmp[0], sizeof(*len));
			memcpy(crc, &tmp[4], sizeof(*crc));
			return true;
		}
	}
	return false;
}

/* 把 img_buf 里的 len 字节写入 slot1，并读回校验 */
static int write_slot1(uint32_t len, uint32_t crc_exp)
{
	const struct flash_area *fa;
	uint8_t pad[16];
	static uint8_t chk[256];
	uint32_t erase_len = ROUND_UP(SLOT1_IMG_OFF + len, SECTOR_SIZE);
	uint32_t pos, crc_got = 0;
	int rc;

	rc = flash_area_open(PARTITION_ID(slot1_partition), &fa);
	if (rc < 0) {
		printk("[w] open rc=%d\n", rc);
		return rc;
	}

	if (erase_len > fa->fa_size) {
		printk("[w] image too large for slot1 (%u > %u)\n", erase_len, fa->fa_size);
		rc = -EINVAL;
		goto out;
	}

	/* 1. 从偏移 0 擦起 */
	printk("[w] erase 0x%x bytes ...\n", erase_len);
	rc = flash_area_erase(fa, 0, erase_len);
	printk("[w] erase rc=%d\n", rc);
	if (rc < 0) {
		goto out;
	}

	/* 2. 从 0x2000 开始，按 16 字节一块写入 */
	printk("[w] write %u bytes ...\n", len);
	for (pos = 0; pos < len; pos += sizeof(pad)) {
		uint32_t n = MIN(sizeof(pad), len - pos);

		if (n == sizeof(pad)) {
			rc = flash_area_write(fa, SLOT1_IMG_OFF + pos, img_buf + pos, sizeof(pad));
		} else {
			/* 最后一块不足 16 字节：用 0xff 补齐 */
			memset(pad, 0xff, sizeof(pad));
			memcpy(pad, img_buf + pos, n);
			rc = flash_area_write(fa, SLOT1_IMG_OFF + pos, pad, sizeof(pad));
		}
		if (rc < 0) {
			printk("[w] write failed at 0x%x rc=%d\n", pos, rc);
			goto out;
		}
	}

	/* 3. 读回算 CRC */
	for (pos = 0; pos < len; ) {
		uint32_t n = MIN(sizeof(chk), len - pos);

		rc = flash_area_read(fa, SLOT1_IMG_OFF + pos, chk, n);
		if (rc < 0) {
			printk("[w] read back failed rc=%d\n", rc);
			goto out;
		}
		crc_got = crc32_ieee_update(crc_got, chk, n);
		pos += n;
	}
	printk("[w] verify: exp=0x%08x got=0x%08x -> %s\n",
	       crc_exp, crc_got, crc_exp == crc_got ? "OK" : "MISMATCH");
	if (crc_exp != crc_got) {
		rc = -EIO;
	}

out:
	flash_area_close(fa);
	return rc;
}
/* 接收一帧固件包：校验长度和 CRC，先不写 flash */
static void recv_image(void)
{
	uint32_t len, crc_exp, crc_got;

	if (!read_header(&len, &crc_exp)) {
		printk("[s] no header, give up\n");
		return;
	}
	if (len == 0 || len > IMG_MAX) {
		printk("[s] bad length %u\n", len);
		return;
	}

	printk("[s] receiving %u bytes ...\n", len);
	if (read_exact(img_buf, len, 3000) < 0) {
		printk("[s] data timeout\n");
		return;
	}

	crc_got = crc32_ieee(img_buf, len);
	printk("[s] crc exp=0x%08x got=0x%08x -> %s\n",
	       crc_exp, crc_got, crc_exp == crc_got ? "OK" : "MISMATCH");
	if (crc_exp != crc_got) {
		printk("[s] CRC mismatch, give up\n");
		return;
	}
	dump_hex("  head", img_buf, 32);

	if (write_slot1(len, crc_exp) == 0) {
		printk("[s] image written to slot1, press 'u' then RESET to upgrade\n");
	}
}



int main(void)
{
	ring_buf_init(&rbuf, sizeof(rbuf_data), rbuf_data);
	uart_irq_callback_user_data_set(console, uart_isr, NULL);
	uart_irq_rx_enable(console);
	if (!device_is_ready(led.port)) {
		printk("Error: LED device %s is not ready\n", led.port->name);
		return 0;
	}

	int ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_ACTIVE);
	if (ret < 0) {
		printk("Error %d: failed to configure LED pin %d\n", ret, led.pin);
		return 0;
	}

	printk("\n%s: running, signed version = %s\n",
	       APP_TAG, CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION);
	printk("%s: keys: u=request upgrade, r=read slot1, s=receive image\n", APP_TAG);
	/* 模拟"自检通过"：确认当前镜像，避免下次复位被回滚。
	 * 想复现"不确认 → 自动回滚"，把这一行注释掉后重新编译即可。
	 */
	boot_write_img_confirmed();

	while (1) {
		uint8_t ch;

		/* 只有真收到字符才往下判 */
		if (ring_buf_get(&rbuf, &ch, 1) == 1) {
			if (ch == 'u') {
				/* 请求 MCUboot 下次开机把 slot1 换上来试运行 */
				int rc = boot_request_upgrade(false);

				printk("%s: boot_request_upgrade() -> %d (0 = OK), now RESET\n",
				       APP_TAG, rc);
			} else if (ch == 'r') {
				dump_slot1(0x2000);   /* B 真正开始的地方 */
				dump_slot1(0x0000);   /* 顺便看看 0 号格是什么 */
			} else if (ch == 's') {
				recv_image();
			}
		}

		gpio_pin_toggle_dt(&led);
		printk(APP_TAG ": LED is %s\n", gpio_pin_get_dt(&led) ? "ON" : "OFF");
		k_msleep(1000);
	}
}
