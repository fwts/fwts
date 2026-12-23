/*
 * Copyright (C) 2026 Xiang W <wangxiang@iscas.ac.cn>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses/>.
 *
 */
#include "fwts.h"
#include "fwts_log.h"

#if defined(FWTS_HAS_ACPI) && defined(FWTS_ARCH_RISCV)

#include "fwts_acpi_object_eval.h"

#include <dirent.h>

/*
 * RISC-V BRS ACPI_040
 *
 * The PCI Memory-mapped Configuration Space (MCFG) table MUST NOT be
 * present if it violates the PCI Firmware Specification.
 *
 * BRS also requires that ECAM-compatible segments described in MCFG
 * are exposed with the standard AML IDs:
 *   _HID PNP0A08, _CID PNP0A03
 * so a generic OS can treat them as standard ECAM without quirks.
 *
 */


/* Standard AML IDs for an ECAM-capable PCI host bridge. */
#define HID_ECAM		"PNP0A08"
#define CID_PCI			"PNP0A03"

static bool offline;
static bool acpi_initialized;
static fwts_acpi_table_info *table;
static fwts_list *memory_map_list;

static int mcfg_brsi_init(fwts_framework *fw)
{
	offline = fw->acpi_table_acpidump_file || fw->acpi_table_path;

	if (fwts_acpi_find_table(fw, "MCFG", 0, &table) != FWTS_OK) {
		fwts_log_error(fw, "Cannot read ACPI tables.");
		return FWTS_ERROR;
	}

	if (fwts_acpi_init(fw) != FWTS_OK) {
		fwts_log_error(fw, "Cannot initialise ACPI.");
		return FWTS_ERROR;
	}
	acpi_initialized = true;


	if (offline) {
		fwts_log_warning(fw, "Since `fwts` loads ACPI tables via `--dumpfile` or `--table-path`, "
					  "it is highly likely that it is running on a machine other than the "
					  "one being tested; consequently, the loading of memory map tables is "
					  "skipped.");
	} else {
		memory_map_list = fwts_memory_map_table_load(fw);
		if (memory_map_list == NULL) {
			fwts_log_warning(fw, "No memory map table found");
		}
	}

	return FWTS_OK;
}

static int mcfg_brsi_deinit(fwts_framework *fw)
{
	if (memory_map_list)
		fwts_memory_map_table_free(memory_map_list);

	if (acpi_initialized)
		fwts_acpi_deinit(fw);

	return FWTS_OK;
}

/*
 * Lowest BDF under /sys/bus/pci/devices on this MCFG segment whose bus
 * lies in the entry's bus window. Names are zero-padded, so strcmp order
 * is BDF order. Returns 0 on success, 1 if none match, -1 if the sysfs
 * directory cannot be opened.
 */
static int mcfg_find_config_device(
	const fwts_acpi_mcfg_configuration *config,
	char *bdf,
	size_t bdf_len,
	uint8_t *bus,
	uint8_t *dev,
	uint8_t *func)
{
	DIR *dir;
	struct dirent *entry;
	bool found = false;

	if ((dir = opendir(FWTS_PCI_DEV_PATH)) == NULL)
		return -1;

	while ((entry = readdir(dir)) != NULL) {
		unsigned int segment, b, d, f;
		char tail;
		size_t len;

		if (entry->d_name[0] == '.')
			continue;

		/*
		 * Kernel pci names are "%04x:%02x:%02x.%d" (12 bytes).
		 * Reject anything that does not fit, and a trailing suffix,
		 * so the name is exactly SSSS:BB:DD.F.
		 */
		len = strlen(entry->d_name);
		if (len == 0 || len >= bdf_len)
			continue;
		if (sscanf(entry->d_name, "%x:%x:%x.%x%c",
			   &segment, &b, &d, &f, &tail) != 4)
			continue;

		if (segment != config->pci_segment_group_number)
			continue;
		if (b > 0xff || d > 31 || f > 7)
			continue;
		if (b < config->start_bus_number || b > config->end_bus_number)
			continue;

		if (found && strcmp(entry->d_name, bdf) >= 0)
			continue;

		found = true;
		*bus = b;
		*dev = d;
		*func = f;
		memcpy(bdf, entry->d_name, len + 1);
	}
	(void)closedir(dir);

	return found ? 0 : 1;
}

static int compare_config_space(
	fwts_framework *fw,
	const fwts_acpi_mcfg_configuration *config)
{
	uint8_t *mapped_config_space;
	uint8_t config_space[16];
	uint8_t bus, dev, func;
	size_t page_size, n;
	bool match;
	char bdf[32];
	char path[PATH_MAX];
	FILE *fp;
	int i, ret;
	uint64_t ecam_addr;

	page_size = fwts_page_size();

	/*
	 * 00:00.0 is not guaranteed to exist. Use the first PCI device on
	 * this segment inside the advertised bus window. MCFG base is the
	 * address of bus 0 (PCIe Base §7.2.2):
	 *   base + (bus << 20) + (dev << 15) + (func << 12)
	 * If the function cannot be read, skip the probe. That is an
	 * access limit, not a firmware failure.
	 */
	ret = mcfg_find_config_device(config, bdf, sizeof(bdf), &bus, &dev, &func);
	if (ret < 0) {
		fwts_skipped(fw,
			"Could not open %s; skipping the ECAM config-space probe.",
			FWTS_PCI_DEV_PATH);
		return FWTS_SKIP;
	}
	if (ret > 0) {
		fwts_skipped(fw,
			"No PCI device on segment %" PRIu16
			" (buses %" PRIu8 "-%" PRIu8 ") under %s; "
			"skipping the ECAM config-space probe.",
			config->pci_segment_group_number,
			config->start_bus_number,
			config->end_bus_number,
			FWTS_PCI_DEV_PATH);
		return FWTS_SKIP;
	}

	snprintf(path, sizeof(path), FWTS_PCI_DEV_PATH "/%s/config", bdf);

	if ((fp = fopen(path, "r")) == NULL) {
		fwts_skipped(fw,
			"Could not open %s; skipping the ECAM config-space probe.",
			path);
		return FWTS_SKIP;
	}
	n = fread(config_space, 1, sizeof(config_space), fp);
	(void)fclose(fp);
	if (n != sizeof(config_space)) {
		fwts_skipped(fw,
			"Could only read %zd bytes from %s; skipping the ECAM config-space probe.",
			n, path);
		return FWTS_SKIP;
	}

	ecam_addr = config->base_address +
		((uint64_t)bus << 20) +
		((uint64_t)dev << 15) +
		((uint64_t)func << 12);

	fwts_log_info(fw,
		"Comparing ECAM config space at 0x%" PRIx64 " with %s.",
		ecam_addr, path);

	if ((mapped_config_space = fwts_mmap(ecam_addr, page_size)) == FWTS_MAP_FAILED) {
		char *data;

		if ((data = fwts_get("/sys/kernel/security/lockdown")) != NULL) {
			if (strstr(data, "[none]") == NULL) {
				free(data);
				fwts_log_info(fw, "Kernel is in lockdown mode. Aborted.");
				fwts_log_info(fw, "Please unlock the kernel before testing.");
				fwts_log_info(fw, "Make sure you disable secureboot and disable "
					"the kernel lockdown, (by kernel parameter lockdown=None).");
				return FWTS_ABORTED;
			}
		}
		free(data);

		fwts_skipped(fw,
			"Cannot mmap PCI config space at 0x%" PRIx64
			"; skipping the ECAM config-space probe.",
			ecam_addr);
		return FWTS_SKIP;
	}

	/* We only need to check if just the config space is readable */
	if (fwts_safe_memread(mapped_config_space, sizeof(config_space)) != FWTS_OK) {
		fwts_skipped(fw,
			"Cannot read PCI config space at 0x%" PRIx64
			"; skipping the ECAM config-space probe.",
			ecam_addr);
		(void)fwts_munmap(mapped_config_space, page_size);
		return FWTS_SKIP;
	}

	/*
	 * Need to explicitly do byte comparisons on region
	 * memcmp() fails as this can do 64 bit reads
	 */
	for (match = true, i = 0; i < 16; i++) {
		if (config_space[i] != mapped_config_space[i]) {
			match = false;
			break;
		}
	}
	(void)fwts_munmap(mapped_config_space, page_size);

	if (match)
		fwts_passed(fw, "PCI config space of %s verified.", bdf);
	else
		fwts_failed(fw, LOG_LEVEL_MEDIUM,
			"ACPI_040_CFG",
			"PCI config space of %s does not match ECAM at 0x%" PRIx64 ".",
			bdf, ecam_addr);

	return FWTS_OK;
}

static ACPI_STATUS mcfg_eval(ACPI_HANDLE object, char *name, uint64_t *value)
{
	ACPI_STATUS status;
	ACPI_OBJECT *obj;
	bool has_default = !strcmp(name, "_SEG") || !strcmp(name, "_BBN");
	ACPI_BUFFER buf = {ACPI_ALLOCATE_BUFFER, NULL};
	status = AcpiEvaluateObject(object, name, NULL, &buf);

	if (status == AE_NOT_FOUND) {
		if (has_default && value)
			*value = 0;
		return has_default ? AE_OK : status;
	}

	if (ACPI_FAILURE(status))
		return status;

	obj = buf.Pointer;
	status = AE_TYPE;
	if (obj && obj->Type == ACPI_TYPE_INTEGER) {
		status = AE_OK;
		if (value)
			*value = obj->Integer.Value;
	}

	if (obj)
		free(obj);

	return status;
}

typedef struct {
	bool		found;
	uint8_t		start;
	uint8_t		end;
} mcfg_bus_range;

static ACPI_STATUS mcfg_crs_bus_callback(
	ACPI_RESOURCE *resource,
	void *context)
{
	mcfg_bus_range *range = context;

	if (!resource || !range)
		return AE_OK;

	if (resource->Type == ACPI_RESOURCE_TYPE_ADDRESS16 &&
	    resource->Data.Address16.ResourceType == ACPI_BUS_NUMBER_RANGE) {
		range->found = true;
		range->start = resource->Data.Address16.Address.Minimum;
		range->end   = resource->Data.Address16.Address.Maximum;
		return AE_CTRL_TERMINATE;
	}

	if (resource->Type == ACPI_RESOURCE_TYPE_ADDRESS32 &&
	    resource->Data.Address32.ResourceType == ACPI_BUS_NUMBER_RANGE) {
		range->found = true;
		range->start = resource->Data.Address32.Address.Minimum;
		range->end   = resource->Data.Address32.Address.Maximum;
		return AE_CTRL_TERMINATE;
	}

	if (resource->Type == ACPI_RESOURCE_TYPE_ADDRESS64 &&
	    resource->Data.Address64.ResourceType == ACPI_BUS_NUMBER_RANGE) {
		range->found = true;
		range->start = resource->Data.Address64.Address.Minimum;
		range->end   = resource->Data.Address64.Address.Maximum;
		return AE_CTRL_TERMINATE;
	}

	return AE_OK;
}

typedef struct {
	char		*name;
	uint16_t	seg;
	uint8_t		bus_start;
	uint8_t		bus_end;
	uint64_t	cba;
	bool		has_seg;
	bool		has_bus_range;
	bool		has_cba;
	bool		match_hid;
	bool		match_cid;
	bool		hid_eval_error;
	bool		cid_eval_error;
	bool		matched;
} mcfg_bridge_info;

static fwts_list bridge_list;

static ACPI_STATUS mcfg_collect_bridge(
	ACPI_HANDLE object,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	mcfg_bridge_info *info;
	mcfg_bus_range range = { false, 0, 0 };
	ACPI_BUFFER name_buf = { ACPI_ALLOCATE_BUFFER, NULL };
	uint64_t seg, bbn;
	fwts_bool hid, cid;
	ACPI_STATUS status;

	FWTS_UNUSED(context);
	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	info = calloc(1, sizeof(*info));
	if (!info || fwts_list_append(&bridge_list, info) == NULL) {
		if (info)
			free(info);
		return AE_NO_MEMORY;
	}

	if (ACPI_SUCCESS(AcpiGetName(object, ACPI_FULL_PATHNAME, &name_buf))) {
		info->name = name_buf.Pointer;
	}

	hid = fwts_acpi_object_hid_is(object, HID_ECAM);
	cid = fwts_acpi_object_cid_contains(object, CID_PCI);
	info->match_hid = hid == FWTS_TRUE;
	info->match_cid = cid == FWTS_TRUE;
	info->hid_eval_error = hid == FWTS_BOOL_ERROR;
	info->cid_eval_error = cid == FWTS_BOOL_ERROR;
	if (!info->match_hid || !info->match_cid) {
		return AE_OK;
	}

	status = mcfg_eval(object, "_SEG", &seg);
	if (ACPI_SUCCESS(status)) {
		info->has_seg = true;
		info->seg = seg;
	} else if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		return status;
	}

	status = AcpiWalkResources(object, "_CRS", mcfg_crs_bus_callback, &range);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		return status;
	}

	if (range.found) {
		info->has_bus_range = true;
		info->bus_start = range.start;
		info->bus_end   = range.end;
	} else {
		status = mcfg_eval(object, "_BBN", &bbn);
		if (ACPI_SUCCESS(status)) {
			info->has_bus_range = true;
			info->bus_start = bbn;
			info->bus_end = bbn;
		} else if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
			return status;
		}
	}

	status = mcfg_eval(object, "_CBA", &info->cba);
	if (ACPI_SUCCESS(status)) {
		info->has_cba = true;
	} else if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		return status;
	}

	return AE_OK;
}

static void mcfg_free_bridge(void *data)
{
	mcfg_bridge_info *br = data;
	if (!br)
		return;
	if (br->name)
		free(br->name);
	free(br);
}

/* Smallest power-of-two >= v (v > 0). Returns 0 on overflow. */
static uint64_t mcfg_next_pow2(uint64_t v)
{
	if (v == 0)
		return 0;
	if (v == 1)
		return 1;
	return 1ULL << (64 - __builtin_clzll(v - 1));
}

/*
 * PCIe Base §7.2.2: the host bridge maps n address bits to the bus number,
 * n >= 1, and those bits must represent every bus up to end_bus. The ECAM
 * base (bus 0) is aligned to 2^(n+20). The number of buses in the MCFG
 * entry is not that decode width.
 */
static uint64_t mcfg_ecam_alignment(uint8_t end_bus)
{
	uint64_t buses = (uint64_t)end_bus + 1;

	if (buses < 2)
		buses = 2;
	return mcfg_next_pow2(buses) << 20;
}

/* Inclusive interval of this entry. MCFG base is the address of bus 0. */
static bool mcfg_decoded_interval(
	const fwts_acpi_mcfg_configuration *config,
	uint64_t *start,
	uint64_t *end)
{
	uint64_t offset = (uint64_t)config->start_bus_number << 20;
	uint64_t buses = (uint64_t)config->end_bus_number -
			 config->start_bus_number + 1;
	uint64_t size = buses << 20;

	if (config->base_address > UINT64_MAX - offset)
		return false;
	*start = config->base_address + offset;
	if (size == 0 || *start > UINT64_MAX - (size - 1))
		return false;
	*end = *start + size - 1;
	return true;
}

typedef struct {
	uint64_t	start;
	uint64_t	end;
} mcfg_mem_range;

typedef struct {
	fwts_list	*ranges;
	bool		nomem;
} mcfg_mb_ctx;

static bool mcfg_ranges_cover(fwts_list *ranges, uint64_t start, uint64_t end)
{
	mcfg_mem_range *range;
	fwts_list_link *item;
	uint64_t best;
	bool found;

	do {
		best = start;
		found = false;
		fwts_list_foreach(item, ranges) {
			range = fwts_list_data(mcfg_mem_range *, item);

			if (range->start <= start && start <= range->end) {
				found = true;
				if (best < range->end)
					best = range->end;
			}
		}
		if (found) {
			if (best >= end)
				return true;
			start = best + 1;
		}
	} while (found);

	return false;
}

/* fwts memory-map end_address is exclusive. The map check is informational. */
static bool mcfg_memory_map_covers(fwts_list *map, uint64_t start, uint64_t end)
{
	fwts_list_link *item;
	uint64_t best;
	bool found;
	do {
		best = start;
		found = false;
		fwts_list_foreach(item, map) {
			fwts_memory_map_entry *entry =
				fwts_list_data(fwts_memory_map_entry *, item);

			if (entry->type != FWTS_MEMORY_MAP_RESERVED &&
			    entry->type != FWTS_MEMORY_MAP_ACPI)
				continue;
			if (entry->start_address <= start && start < entry->end_address) {
				found = true;
				if (best + 1 < entry->end_address)
					best = entry->end_address - 1;
			}
		}
		if (found) {
			if (best >= end)
				return true;
			start = best + 1;
		}
	} while (found);
	return false;
}

static ACPI_STATUS mcfg_add_mem_range(fwts_list *list, uint64_t min, uint64_t len)
{
	mcfg_mem_range *range;

	if (len == 0 || min > UINT64_MAX - (len - 1))
		return AE_OK;

	range = calloc(1, sizeof(*range));
	if (range == NULL || fwts_list_append(list, range) == NULL) {
		if (range)
			free(range);
		return AE_NO_MEMORY;
	}
	range->start = min;
	range->end = min + len - 1;
	return AE_OK;
}

static ACPI_STATUS mcfg_mb_resource(ACPI_RESOURCE *resource, void *context)
{
	fwts_list *ranges = context;
	uint64_t min, len;

	if (resource == NULL || ranges == NULL)
		return AE_OK;

	switch (resource->Type) {
	case ACPI_RESOURCE_TYPE_MEMORY32:
		min = resource->Data.Memory32.Minimum;
		len = resource->Data.Memory32.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
		min = resource->Data.FixedMemory32.Address;
		len = resource->Data.FixedMemory32.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS16:
		if (resource->Data.Address16.ResourceType != ACPI_MEMORY_RANGE)
			return AE_OK;
		min = resource->Data.Address16.Address.Minimum;
		len = resource->Data.Address16.Address.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS32:
		if (resource->Data.Address32.ResourceType != ACPI_MEMORY_RANGE)
			return AE_OK;
		min = resource->Data.Address32.Address.Minimum;
		len = resource->Data.Address32.Address.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS64:
		if (resource->Data.Address64.ResourceType != ACPI_MEMORY_RANGE)
			return AE_OK;
		min = resource->Data.Address64.Address.Minimum;
		len = resource->Data.Address64.Address.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
		if (resource->Data.ExtAddress64.ResourceType != ACPI_MEMORY_RANGE)
			return AE_OK;
		min = resource->Data.ExtAddress64.Address.Minimum;
		len = resource->Data.ExtAddress64.Address.AddressLength;
		break;
	default:
		return AE_OK;
	}

	return mcfg_add_mem_range(ranges, min, len);
}

static ACPI_STATUS mcfg_mb_device(
	ACPI_HANDLE object,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	fwts_list *ranges = context;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	status = AcpiWalkResources(object, "_CRS", mcfg_mb_resource, ranges);
	/*
	 * A missing _CRS is not a reservation failure for this device.
	 * Return AE_OK so AcpiGetDevices keeps walking the others.
	 */
	if (status == AE_NOT_FOUND)
		return AE_OK;
	return status;
}

static ACPI_STATUS mcfg_collect_motherboard(fwts_list *ranges)
{
	ACPI_STATUS status;

	status = AcpiGetDevices("PNP0C01", mcfg_mb_device, ranges, NULL);
	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND)
		status = AcpiGetDevices("PNP0C02", mcfg_mb_device, ranges, NULL);

	return status;
}

static int mcfg_brsi_test1(fwts_framework *fw)
{
	fwts_acpi_table_mcfg *mcfg;
	fwts_acpi_mcfg_configuration *config;
	int nr, i;
	const char *memory_map_name;
	fwts_list_link *item;
	mcfg_bridge_info *br;
	bool passed = true;
	bool found, cba_mismatch;
	uint64_t align;
	uint64_t interval_start, interval_end;
	fwts_list mb_ranges;
	ACPI_STATUS status;

	if (table == NULL || table->length == 0) {
		fwts_passed(fw,
			"MCFG is not present. RISC-V BRS ACPI_040 allows "
			"omitting MCFG when there is no ECAM-compatible "
			"PCIe segment to describe.");
		return FWTS_OK;
	}

	memory_map_name = fwts_memory_map_name(fw->firmware_type);

	if (table->length < sizeof(fwts_acpi_table_mcfg)) {
		fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_SIZE",
			"Invalid MCFG ACPI table size: got %zd bytes expecting more",
			table->length);
		fwts_advice(fw,
			"MCFG table must be least %zd bytes (header size) with "
			"multiples of %zd bytes for each MCFG entry.",
			sizeof(fwts_acpi_table_mcfg),
			sizeof(fwts_acpi_mcfg_configuration));
		return FWTS_ERROR;
	}

	mcfg = (fwts_acpi_table_mcfg *)table->data;
	nr = (table->length - sizeof(fwts_acpi_table_mcfg)) /
	     sizeof(fwts_acpi_mcfg_configuration);
	if (!nr) {
		fwts_failed(fw, LOG_LEVEL_MEDIUM, "ACPI_040_NO_ENTRY",
			"No MCFG ACPI table entries");
		return FWTS_ERROR;
	}

	if (table->length != sizeof(fwts_acpi_table_mcfg) + nr * sizeof(fwts_acpi_mcfg_configuration)) {
		fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_LENGTH",
			"MCFG table is not a multiple of record size");
		return FWTS_ERROR;
	}

	if (mcfg->reserved != 0) {
		passed = false;
		fwts_failed(fw, LOG_LEVEL_MEDIUM, "ACPI_040_HDR_RESERVED",
			"MCFG header reserved field is 0x%" PRIx64 ", expected zero.",
			mcfg->reserved);
	}

	fwts_list_init(&bridge_list);
	status = AcpiGetDevices(HID_ECAM, mcfg_collect_bridge, fw, NULL);
	if (ACPI_FAILURE(status)) {
		fwts_warning(fw,
			"Could not enumerate PCIe host bridges with _HID %s (%s). "
			"The host-bridge check was not completed.",
			HID_ECAM, AcpiFormatException(status));
		fwts_list_free_items(&bridge_list, mcfg_free_bridge);
		return FWTS_OK;
	}
	if (fwts_list_len(&bridge_list) == 0) {
		fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_NO_BRIDGE",
			"MCFG is present but no PCIe host bridge with _HID %s was found. "
			"ECAM-compatible segments must be exposed with standard AML IDs "
			"(_HID %s, _CID %s) so a generic OS can use them without quirks.",
			HID_ECAM, HID_ECAM, CID_PCI);
		fwts_list_free_items(&bridge_list, mcfg_free_bridge);
		return FWTS_ERROR;
	}

	fwts_list_init(&mb_ranges);
	status = mcfg_collect_motherboard(&mb_ranges);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"Could not evaluate ACPI motherboard resources "
			"(PNP0C01/PNP0C02 _CRS) (%s). "
			"The ECAM reservation check was not completed.",
			AcpiFormatException(status));
		fwts_list_free_items(&mb_ranges, free);
		fwts_list_free_items(&bridge_list, mcfg_free_bridge);
		return FWTS_OK;
	}
	if (status == AE_NOT_FOUND || fwts_list_len(&mb_ranges) == 0) {
		passed = false;
		fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_NO_MB",
			"No ACPI motherboard resources (PNP0C01/PNP0C02) were found.");
	}

	config = &mcfg->configuration[0];
	for (i = 0; i < nr; i++, config++) {
		fwts_log_info_verbatim(fw, "Configuration Entry #%d:", i);
		fwts_log_info_verbatim(fw, "  Base Address  : 0x%" PRIx64, config->base_address);
		fwts_log_info_verbatim(fw, "  Segment       : %" PRIu16, config->pci_segment_group_number);
		fwts_log_info_verbatim(fw, "  Start bus     : %" PRIu8, config->start_bus_number);
		fwts_log_info_verbatim(fw, "  End bus       : %" PRIu8, config->end_bus_number);

		/* reserved must be 0 */
		if (config->reserved[0] || config->reserved[1] || config->reserved[2] || config->reserved[3]) {
			passed = false;
			fwts_failed(fw, LOG_LEVEL_MEDIUM, "ACPI_040_ENTRY_RESERVED",
				"MCFG entry %d: reserved field is not zero", i);
		}

		/* start_bus <= end_bus. Do not use a reversed range. */
		if (config->start_bus_number > config->end_bus_number) {
			passed = false;
			fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_BUS",
				"MCFG entry %d: start_bus (%u) > end_bus (%u)", i,
				config->start_bus_number, config->end_bus_number);
			continue;
		}

		/*
		 * Enough bus bits for the highest bus number, not for
		 * (end_bus - start_bus + 1). Base is the bus 0 address.
		 */
		align = mcfg_ecam_alignment(config->end_bus_number);
		if (align == 0 || (config->base_address & (align - 1))) {
			passed = false;
			fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_ALIGN",
				"MCFG entry #%d base 0x%" PRIx64
				" is not aligned to 0x%" PRIx64
				" (2^(n+20), n bus bits enough for highest bus %u).",
				i, config->base_address, align,
				config->end_bus_number);
		}

		if (!mcfg_decoded_interval(config, &interval_start, &interval_end)) {
			passed = false;
			fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_OVERFLOW",
				"MCFG entry #%d decoded ECAM interval overflows.", i);
		} else if (fwts_list_len(&mb_ranges) > 0 &&
			   !mcfg_ranges_cover(&mb_ranges, interval_start, interval_end)) {
			passed = false;
			fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_RSVD",
				"MCFG entry #%d decoded ECAM interval 0x%" PRIx64
				"-0x%" PRIx64 " is not fully reserved by ACPI "
				"motherboard resources (PNP0C01/PNP0C02 _CRS).",
				i, interval_start, interval_end);
			fwts_advice(fw,
				"Reserve the whole ECAM window in a PNP0C01 or "
				"PNP0C02 _CRS memory descriptor. Reporting the same "
				"window in the UEFI memory map is optional.");
		} else if (memory_map_list != NULL &&
			   !mcfg_memory_map_covers(memory_map_list,
						  interval_start, interval_end)) {
			fwts_log_info(fw,
				"MCFG entry #%d decoded ECAM interval 0x%" PRIx64
				"-0x%" PRIx64 " is not reported reserved in %s. "
				"Reservation in the UEFI memory map is optional.",
				i, interval_start, interval_end, memory_map_name);
		}

		for (int j = i + 1; j < nr; j++) {
			fwts_acpi_mcfg_configuration *a = &mcfg->configuration[i];
			fwts_acpi_mcfg_configuration *b = &mcfg->configuration[j];

			if (b->start_bus_number > b->end_bus_number)
				continue;
			if (a->pci_segment_group_number == b->pci_segment_group_number && !(
			    a->start_bus_number > b->end_bus_number ||
			    b->start_bus_number > a->end_bus_number)) {
				passed = false;
				fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_OVERLAP",
					"MCFG entries #%d and #%d on segment %u have overlapping bus ranges.",
					i, j, a->pci_segment_group_number);
			}
		}

		found = false;
		cba_mismatch = false;
		fwts_list_foreach(item, &bridge_list) {
			br = fwts_list_data(mcfg_bridge_info *, item);
			if (br->matched)
				continue;
			if (!br->match_hid)
				continue;
			if (!br->match_cid)
				continue;
			if (!br->has_seg)
				continue;
			if (br->seg != config->pci_segment_group_number)
				continue;
			if (!br->has_bus_range)
				continue;
			if (br->bus_start >= config->start_bus_number &&
				br->bus_end   <= config->end_bus_number) {
				found = true;
				br->matched = true;
				if (br->has_cba && br->cba != config->base_address) {
					passed = false;
					cba_mismatch = true;
					fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_CBA",
					"Host bridge _CBA 0x%" PRIx64
					" does not match MCFG entry #%d base "
					"address 0x%" PRIx64 ".",
					br->cba, i, config->base_address);
				}
			}
		}

		if (!found) {
			passed = false;
			fwts_failed(fw, LOG_LEVEL_HIGH, "ACPI_040_NO_MATCH",
				"MCFG entry #%d segment %" PRIu16
				" (buses %" PRIu8 "-%" PRIu8 ", base 0x%" PRIx64
				") has no host bridge with _HID %s, _CID %s "
				"and matching _SEG.",
				i, config->pci_segment_group_number,
				config->start_bus_number,
				config->end_bus_number,
				config->base_address,
				HID_ECAM, CID_PCI);
			continue;
		}

		if (!cba_mismatch) {
			fwts_log_info(fw,
				"MCFG entry #%d segment %" PRIu16
				" buses %" PRIu8 "-%" PRIu8 " base 0x%" PRIx64
				" matches a host bridge with _HID %s, _CID %s "
				"and _SEG.",
				i, config->pci_segment_group_number,
				config->start_bus_number, config->end_bus_number,
				config->base_address,
				HID_ECAM, CID_PCI);
		}
	}

	fwts_list_foreach(item, &bridge_list) {
		br = fwts_list_data(mcfg_bridge_info *, item);

		if (br->hid_eval_error || br->cid_eval_error) {
			if (br->hid_eval_error)
				fwts_warning(fw,
					"Could not read _HID of device %s. "
					"The %s check was not completed.",
					br->name ? br->name : "(unknown)", HID_ECAM);
			if (br->cid_eval_error)
				fwts_warning(fw,
					"Could not read _CID of device %s. "
					"The %s check was not completed.",
					br->name ? br->name : "(unknown)", CID_PCI);
			continue;
		}
		if (!br->match_hid) {
			fwts_log_warning(fw,
				"Device %s matches %s via _HID or _CID, but _HID is not %s.",
				br->name ? br->name : "(unknown)", HID_ECAM, HID_ECAM);
			continue;
		}
		if (!br->match_cid) {
			fwts_log_warning(fw,
				"Device %s has _HID %s but _CID does not contain %s.",
				br->name ? br->name : "(unknown)", HID_ECAM, CID_PCI);
			continue;
		}

		if (!br->matched && !br->has_cba) {
			fwts_warning(fw,
				"PNP0A08 bridge %s (segment %u, buses %u-%u) is "
				"neither covered by an MCFG entry nor has _CBA. "
				"A generic OS may not have ECAM access to this "
				"bridge (BRS §8.3.8).",
				br->name ? br->name : "(unknown)",
				br->seg, br->bus_start, br->bus_end);
		}

		if (!br->has_bus_range) {
			fwts_log_info(fw,
				"PNP0A08 bridge %s on segment %u has no bus range "
				"(_CRS or _BBN). Matching against MCFG entries was skipped.",
				br->name ? br->name : "(unknown)", br->seg);
		}
	}

	if (passed) {
		fwts_passed(fw,
			"MCFG table is structurally valid (bus ranges, header and "
			"entry reserved fields, ECAM base aligned to 2^(n+20) for "
			"the highest bus number, no overlapping ranges), the decoded "
			"ECAM interval is reserved in ACPI motherboard resources, "
			"and each entry matches a standard %s/%s host bridge "
			"(_SEG, and _CBA when present).",
			HID_ECAM, CID_PCI);
	}


	fwts_list_free_items(&mb_ranges, free);
	fwts_list_free_items(&bridge_list, mcfg_free_bridge);

	return FWTS_OK;
}

static int mcfg_brsi_test2(fwts_framework *fw)
{
	fwts_acpi_table_mcfg *mcfg;

	if (table == NULL || table->length == 0 || table->data == NULL) {
		fwts_skipped(fw,
			"MCFG is not present; ECAM config-space probe skipped.");
		return FWTS_SKIP;
	}

	if (table->length < sizeof(fwts_acpi_table_mcfg) + sizeof(fwts_acpi_mcfg_configuration)) {
		fwts_skipped(fw,
			"MCFG has no complete entry; ECAM config-space probe skipped.");
		return FWTS_SKIP;
	}

	if (offline) {
		fwts_skipped(fw,
			"ACPI tables were loaded from --dumpfile or --table-path; "
			"host PCI sysfs and /dev/mem are not used to judge this system.");
		return FWTS_SKIP;
	}

	mcfg = (fwts_acpi_table_mcfg *)table->data;

	return compare_config_space(fw, &mcfg->configuration[0]);
}

static fwts_framework_minor_test mcfg_brsi_tests[] = {
	{ mcfg_brsi_test1,
	  "Check MCFG ACPI_040 table structure, ECAM base alignment and host-bridge pairing." },
	{mcfg_brsi_test2,
	  "Validate MCFG PCI config space is readable and matches sysfs."},
	{ NULL, NULL }
};

static fwts_framework_ops mcfg_brsi_ops = {
	.description = "RISC-V BRS-I MCFG PCI Memory-mapped Configuration Space test.",
	.init        = mcfg_brsi_init,
	.deinit      = mcfg_brsi_deinit,
	.minor_tests = mcfg_brsi_tests
};

FWTS_REGISTER("mcfg_brsi", &mcfg_brsi_ops, FWTS_TEST_ANYTIME, FWTS_FLAG_BRSI)

#endif
