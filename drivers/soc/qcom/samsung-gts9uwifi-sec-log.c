// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal persistent console for Samsung Galaxy Tab S9 Ultra bring-up.
 *
 * Samsung's bootloader and downstream recovery share a 2 MiB ring named
 * sec_log_buf.  Recovery's sec_log_buf driver exposes the previous contents
 * through /proc/last_kmsg.  Keep the on-memory header compatible so early
 * mainline failures can be diagnosed without photographing the framebuffer.
 */

#include <linux/console.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>

#define SEC_LOG_MAGIC	0x4d474f4c /* "LOGM" on little-endian ARM64 */

struct sec_log_header {
	u32 boot_count;
	u32 magic;
	u32 index;
	u32 previous_index;
	u8 data[];
};

struct gts9uwifi_sec_log {
	struct sec_log_header *header;
	size_t data_size;
	struct console console;
};

static struct gts9uwifi_sec_log *sec_log;

static void notrace gts9uwifi_sec_log_write(struct console *console,
					     const char *text,
					     unsigned int count)
{
	struct gts9uwifi_sec_log *log = sec_log;
	size_t first;
	u32 index;

	if (!log || !count || !log->data_size)
		return;

	if (count > log->data_size) {
		text += count - log->data_size;
		count = log->data_size;
	}

	index = READ_ONCE(log->header->index);
	first = min_t(size_t, count, log->data_size - index % log->data_size);
	memcpy(&log->header->data[index % log->data_size], text, first);
	if (first != count)
		memcpy(log->header->data, text + first, count - first);

	/*
	 * Match the downstream ring: index is monotonically increasing.  Keep
	 * previous_index current as well.  Samsung's boot path normally snapshots
	 * it on a firmware-driven reset, but a manual key reboot from a mainline
	 * panic bypasses that step.  Recovery uses previous_index as the length of
	 * /proc/last_kmsg, so updating it here preserves the mainline stream in
	 * both cases.
	 */
	index += count;
	WRITE_ONCE(log->header->index, index);
	WRITE_ONCE(log->header->previous_index, index);
}

static int gts9uwifi_sec_log_probe(struct platform_device *pdev)
{
	struct device_node *memory_node;
	struct reserved_mem *reserved;
	struct gts9uwifi_sec_log *log;
	void *memory;

	memory_node = of_parse_phandle(pdev->dev.of_node, "memory-region", 0);
	if (!memory_node)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "missing memory-region\n");

	reserved = of_reserved_mem_lookup(memory_node);
	of_node_put(memory_node);
	if (!reserved || reserved->size <= sizeof(struct sec_log_header))
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "invalid sec_log_buf reservation\n");

	log = devm_kzalloc(&pdev->dev, sizeof(*log), GFP_KERNEL);
	if (!log)
		return -ENOMEM;

	memory = devm_memremap(&pdev->dev, reserved->base, reserved->size,
			       MEMREMAP_WB);
	if (IS_ERR(memory))
		return dev_err_probe(&pdev->dev, PTR_ERR(memory),
				     "cannot map sec_log_buf\n");

	log->header = memory;
	log->data_size = reserved->size - sizeof(*log->header);

	if (READ_ONCE(log->header->magic) != SEC_LOG_MAGIC) {
		WRITE_ONCE(log->header->boot_count, 0);
		WRITE_ONCE(log->header->magic, SEC_LOG_MAGIC);
	}
	WRITE_ONCE(log->header->boot_count,
		   READ_ONCE(log->header->boot_count) + 1);
	WRITE_ONCE(log->header->previous_index,
		   READ_ONCE(log->header->index));
	WRITE_ONCE(log->header->index, 0);

	strscpy(log->console.name, "sec_log", sizeof(log->console.name));
	log->console.write = gts9uwifi_sec_log_write;
	log->console.flags = CON_ENABLED | CON_ANYTIME | CON_PRINTBUFFER;
	log->console.index = -1;

	sec_log = log;
	register_console(&log->console);
	platform_set_drvdata(pdev, log);

	dev_info(&pdev->dev, "persistent console at %pa (%zu bytes)\n",
		 &reserved->base, (size_t)reserved->size);
	return 0;
}

static void gts9uwifi_sec_log_remove(struct platform_device *pdev)
{
	struct gts9uwifi_sec_log *log = platform_get_drvdata(pdev);

	unregister_console(&log->console);
	sec_log = NULL;
}

static const struct of_device_id gts9uwifi_sec_log_of_match[] = {
	{ .compatible = "samsung,gts9uwifi-sec-kernel-log" },
	{ }
};
MODULE_DEVICE_TABLE(of, gts9uwifi_sec_log_of_match);

static struct platform_driver gts9uwifi_sec_log_driver = {
	.probe = gts9uwifi_sec_log_probe,
	.remove = gts9uwifi_sec_log_remove,
	.driver = {
		.name = "gts9uwifi-sec-kernel-log",
		.of_match_table = gts9uwifi_sec_log_of_match,
	},
};
builtin_platform_driver(gts9uwifi_sec_log_driver);
