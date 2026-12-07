// SPDX-License-Identifier: GPL-2.0-only
// Copyright(c) 2026 Intel Corporation. All rights reserved.

#include <linux/platform_device.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <cxl/mailbox.h>
#include <cxlmem.h>

#define MOCK_ACCEL_DPA_CAPACITY SZ_1G

struct mock_cxl_accel {
	struct cxl_dev_state cxlds;
	struct cxl_memdev *cxlmd;
};

/*
 * Region operations do not wait for a busy root decoder. Keep the probe-time
 * region operations of the accelerators from contending with each other.
 */
static DEFINE_MUTEX(mock_accel_region_lock);

static int mock_accel_check_range(struct cxl_memdev *cxlmd,
				  struct range *range, u64 size)
{
	if (range->start > range->end || range_len(range) != size) {
		dev_err(&cxlmd->dev, "invalid HPA range %pra (expected %llu bytes)\n",
			range, size);
		return -ERANGE;
	}
	return 0;
}

static int mock_accel_expect_empty(struct cxl_memdev *cxlmd)
{
	struct range range = { };
	int rc;

	rc = devm_cxl_attach_mem_region(cxlmd, &range);
	if (rc != -ENXIO) {
		dev_err(&cxlmd->dev, "empty attach returned %d (expected -ENXIO)\n", rc);
		return -EINVAL;
	}
	if (range_len(&range)) {
		dev_err(&cxlmd->dev, "empty attach returned nonempty range %pra\n", &range);
		return -ERANGE;
	}
	return 0;
}

static int mock_accel_create_region(struct cxl_memdev *cxlmd, u64 size,
				    struct range *range)
{
	int rc;

	rc = devm_cxl_create_ram_region(cxlmd, size);
	if (rc)
		return dev_err_probe(&cxlmd->dev, rc, "region creation failed\n");
	rc = devm_cxl_attach_mem_region(cxlmd, range);
	if (rc)
		return dev_err_probe(&cxlmd->dev, rc, "region attach failed\n");
	return mock_accel_check_range(cxlmd, range, size);
}

static int mock_accel_release_region(struct cxl_memdev *cxlmd)
{
	struct cxl_dev_state *cxlds = cxlmd->cxlds;
	int rc;

	rc = cxl_release_mem_region(cxlmd);
	if (rc)
		return dev_err_probe(&cxlmd->dev, rc, "region release failed\n");
	if (!device_is_registered(&cxlmd->dev) || cxlmd->cxlds != cxlds ||
	    resource_size(&cxlds->dpa_res) != MOCK_ACCEL_DPA_CAPACITY ||
	    cxl_part_size(cxlds, CXL_PARTMODE_RAM) != MOCK_ACCEL_DPA_CAPACITY) {
		dev_err(&cxlmd->dev, "region release changed memdev or capacity pool\n");
		return -EINVAL;
	}
	return mock_accel_expect_empty(cxlmd);
}

static int mock_accel_cycle_regions(struct cxl_memdev *cxlmd, u64 size,
				    struct range *range)
{
	int rc;

	for (int i = 0; i < 2; i++) {
		rc = mock_accel_release_region(cxlmd);
		if (rc)
			return rc;
		/* Test a partial mapping, then restore the size used on reprobe. */
		rc = mock_accel_create_region(cxlmd, i ? size : SZ_256M, range);
		if (rc)
			return rc;
	}
	return 0;
}

static struct cxl_memdev *mock_accel_register(struct cxl_dev_state *cxlds,
					      int id, u64 size, struct range *range)
{
	struct cxl_memdev *cxlmd;
	int rc;

	/* Keep the firmware-configured accelerator on the legacy API. */
	if (id == 0)
		return devm_cxl_probe_mem(cxlds, range);
	cxlmd = devm_cxl_register_mem(cxlds);
	if (IS_ERR(cxlmd))
		return cxlmd;
	rc = devm_cxl_attach_mem_region(cxlmd, range);
	if (rc == -ENXIO) {
		if (range_len(range))
			return ERR_PTR(-ERANGE);
		rc = mock_accel_create_region(cxlmd, size, range);
	}
	return rc ? ERR_PTR(rc) : cxlmd;
}

static int cxl_mock_accel_probe(struct platform_device *pdev)
{
	struct mock_cxl_accel *cxl_accel;
	struct device *dev = &pdev->dev;
	struct cxl_dev_state *cxlds;
	struct cxl_memdev *cxlmd;
	struct range mock_range;
	u64 region_size = pdev->id == 0 ? SZ_512M : SZ_256M;
	int rc;

	cxl_accel = devm_cxl_dev_state_create(&pdev->dev, CXL_DEVTYPE_DEVMEM,
					      pdev->id + 1, 0,
					      struct mock_cxl_accel, cxlds,
					      false);
	if (!cxl_accel)
		return -ENOMEM;

	cxlds = &cxl_accel->cxlds;
	cxlds->media_ready = true;
	rc = cxl_set_capacity(cxlds, MOCK_ACCEL_DPA_CAPACITY);
	if (rc)
		return rc;

	guard(mutex)(&mock_accel_region_lock);
	cxlmd = mock_accel_register(cxlds, pdev->id, region_size, &mock_range);
	if (IS_ERR(cxlmd))
		return PTR_ERR(cxlmd);

	rc = mock_accel_check_range(cxlmd, &mock_range, region_size);
	if (rc)
		return rc;
	rc = mock_accel_cycle_regions(cxlmd, region_size, &mock_range);
	if (rc)
		return rc;
	cxl_accel->cxlmd = cxlmd;

	dev_dbg(dev, "Probed mock accelerator with range %pra\n", &mock_range);

	return 0;
}

static const struct platform_device_id cxl_mock_accel_ids[] = {
	{ .name = "cxl_type2_accel" },
	{ }
};
MODULE_DEVICE_TABLE(platform, cxl_mock_accel_ids);

static struct platform_driver cxl_mock_accel_driver = {
	.probe = cxl_mock_accel_probe,
	.id_table = cxl_mock_accel_ids,
	.driver = {
		.name = KBUILD_MODNAME,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};

module_platform_driver(cxl_mock_accel_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("cxl_test: accelerator device mock module");
MODULE_IMPORT_NS("CXL");
