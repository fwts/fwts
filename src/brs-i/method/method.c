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

#if defined(FWTS_HAS_ACPI) && defined(FWTS_ARCH_RISCV)

#include "fwts_acpi_object_eval.h"
#include <acmacros.h>
#include <aclocal.h>
#include <acobject.h>
#include <acstruct.h>
#include <acutils.h>
#include <fwts_uefi.h>
#include <fwts_efi_module.h>

/* Standard AML IDs for an ECAM-capable PCI host bridge. */
#define CID_PCI			"PNP0A03"
#define HID_ECAM		"PNP0A08"
#define HID_CPU			"ACPI0007"
#define HID_CONTAINER		"ACPI0010"
/* ACPI Time and Alarm Device, same HID as src/acpi/devices/time/time.c. */
#define HID_TAD			"ACPI000E"
#define HID_PLIC		"RSCV0001"
#define HID_APLIC		"RSCV0002"
#define HID_UART		"RSCV0003"

/* RISC-V FFH LPI entry method types (bits[63:60]). */
#define LPI_FFH_TYPE_WFI		0x0
#define LPI_FFH_TYPE_SBI_HSM		0x1

/* Indices into the _LPI package (ACPI 6.6 section 8.4.3.3). */
#define LPI_IDX_REVISION		0
#define LPI_IDX_LEVELID			1
#define LPI_IDX_COUNT			2
#define LPI_STATE_FIRST			3
#define LPI_STATE_MIN_ENT		7
#define LPI_ST_MIN_RESIDENCY		0
#define LPI_ST_WAKE_LATENCY		1
#define LPI_ST_FLAGS			2
#define LPI_ST_FLAG_ENABLED		0x1
#define LPI_ST_ARCH_FLAGS		3
#define LPI_ST_RES_FREQ			4
#define LPI_ST_PARENT_STATE		5
#define LPI_ST_ENTRY_METHOD		6
#define LPI_ST_RES_COUNTER		7
#define LPI_ST_USAGE_COUNTER		8
#define LPI_ST_NAME			9
#define LPI_ARCH_FLAGS_RESERVED_MASK	(~0x1ULL)

#define SBI_HSM_SUSP_NON_RET_BIT		0x80000000
#define SBI_HSM_SUSP_PLAT_BASE			0x10000000
#define SBI_HSM_SUSPEND_RET_DEFAULT		0x00000000
#define SBI_HSM_SUSPEND_RET_PLATFORM		SBI_HSM_SUSP_PLAT_BASE
#define SBI_HSM_SUSPEND_NON_RET_DEFAULT		SBI_HSM_SUSP_NON_RET_BIT
#define SBI_HSM_SUSPEND_NON_RET_PLATFORM	(SBI_HSM_SUSP_NON_RET_BIT | \
						 SBI_HSM_SUSP_PLAT_BASE)

/* Generic Register Descriptor (ACPI 6.4.3.7): 0x82 + length word + 12-byte GAS. */
#define AML_GENERIC_REG_DESC		0x82
#define AML_GENERIC_REG_MIN_LEN		15
#define ACPI_ADR_SPACE_FFH		0x7F
#define CPPC_FFH_TYPE_SBI		0x1
#define CPPC_FFH_TYPE_CSR		0x2

#define CPPC_V2_REV			2
#define CPPC_V3_REV			3
#define CPPC_V4_REV			4
#define CPPC_V2_NUM_ENT			21
#define CPPC_V3_NUM_ENT			23
#define CPPC_V4_NUM_ENT			25

/* Indices into the _CPC package (ACPI 8.4.6.1). */
#define CPC_IDX_NUM_ENTRIES		0
#define CPC_IDX_REVISION		1
#define CPC_IDX_HIGHEST_PERF		2
#define CPC_IDX_NOMINAL_PERF		3
#define CPC_IDX_LOW_NONLINEAR_PERF	4
#define CPC_IDX_LOWEST_PERF		5
#define CPC_IDX_DESIRED_PERF		7
#define CPC_IDX_MIN_PERF		8
#define CPC_IDX_MAX_PERF		9
#define CPC_IDX_REF_CTR			13
#define CPC_IDX_DELIVERED_CTR		14
#define CPC_IDX_AUTO_SEL		17
#define CPC_IDX_AUTO_ACT_WINDOW		18
#define CPC_IDX_ENERGY_PERF		19

static fwts_acpi_table_info *mtable;
static bool acpi_initialized;
static bool no_os_idle_states;
static bool no_os_perf_ctrl;
static bool no_osbus_rtc;

static int method_brsi_init(fwts_framework *fw)
{
	if (fwts_acpi_init(fw) != FWTS_OK) {
		fwts_log_error(fw, "Cannot initialise ACPI.");
		return FWTS_ERROR;
	}
	acpi_initialized = true;

	return FWTS_OK;
}

static int method_brsi_deinit(fwts_framework *fw)
{
	if (acpi_initialized)
		return fwts_acpi_deinit(fw);
	return FWTS_OK;
}

typedef struct {
	fwts_framework *fw;
	char device_path[128];
	int io_num;
} method_brsi_aml010_rc;

typedef struct {
	fwts_framework *fw;
	unsigned int found;
	unsigned int walk_failed_counter;
	unsigned int has_io_counter;
} method_brsi_aml010_ctx;

static ACPI_STATUS method_brsi_aml010_crs_walk(ACPI_RESOURCE *resource, void *context)
{
	method_brsi_aml010_rc *rc = context;
	fwts_framework *fw = rc->fw;
	const char *desc = NULL;
	uint64_t min;
	uint64_t length;

	switch (resource->Type) {
	case ACPI_RESOURCE_TYPE_IO:
		desc = "IO";
		min = resource->Data.Io.Minimum;
		length = resource->Data.Io.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_FIXED_IO:
		desc = "FixedIO";
		min = resource->Data.FixedIo.Address;
		length = resource->Data.FixedIo.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS16:
		if (resource->Data.Address16.ResourceType == ACPI_IO_RANGE) {
			desc = "WordIO";
			min = resource->Data.Address16.Address.Minimum;
			length = resource->Data.Address16.Address.AddressLength;
		}
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS32:
		if (resource->Data.Address32.ResourceType == ACPI_IO_RANGE) {
			desc = "DWordIO";
			min = resource->Data.Address32.Address.Minimum;
			length = resource->Data.Address32.Address.AddressLength;
		}
		break;
	case ACPI_RESOURCE_TYPE_ADDRESS64:
		if (resource->Data.Address64.ResourceType == ACPI_IO_RANGE) {
			desc = "QWordIO";
			min = resource->Data.Address64.Address.Minimum;
			length = resource->Data.Address64.Address.AddressLength;
		}
		break;
	case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
		if (resource->Data.ExtAddress64.ResourceType == ACPI_IO_RANGE) {
			desc = "ExtendedIO";
			min = resource->Data.ExtAddress64.Address.Minimum;
			length = resource->Data.ExtAddress64.Address.AddressLength;
		}
		break;
	default:
		break;
	}

	if (desc) {
		rc->io_num++;
		fwts_log_info(fw,
			"PCIe Root Complex %s _CRS has I/O range descriptor %s "
			"(min=0x%" PRIx64 ", length=0x%" PRIx64 ").",
			rc->device_path[0] ? rc->device_path : "(unknown)",
			desc, min, length);
	}

	return AE_OK;
}

static void method_brsi_acpi_fullname(ACPI_HANDLE handle, char *out, size_t out_size)
{
	ACPI_BUFFER buf;

	if (!out || !out_size)
		return;

	buf.Pointer = out;
	buf.Length = out_size;
	out[0] = '\0';
	if (ACPI_FAILURE(AcpiGetName(handle, ACPI_FULL_PATHNAME, &buf)))
		strncpy(out, "(unknown)", out_size - 1);
}

static ACPI_STATUS method_brsi_aml010_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml010_ctx *ctx = context;
	fwts_framework *fw = ctx->fw;
	method_brsi_aml010_rc rc;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	memset(&rc, 0, sizeof(rc));
	rc.fw = fw;
	method_brsi_acpi_fullname(handle, rc.device_path, sizeof(rc.device_path));

	fwts_log_info(fw,
		"Checking _CRS of PCIe Root Complex %s (HID %s / CID %s).",
		rc.device_path, HID_ECAM, CID_PCI);

	status = AcpiWalkResources(handle, METHOD_NAME__CRS,
		method_brsi_aml010_crs_walk, &rc);
	if (ACPI_FAILURE(status)) {
		ctx->walk_failed_counter++;
		fwts_log_error(fw,
			"Failed to walk _CRS of %s: %s.",
			rc.device_path, AcpiFormatException(status));
	}

	if (rc.io_num)
		ctx->has_io_counter++;
	ctx->found++;

	return AE_OK;
}

static int method_brsi_aml010(fwts_framework *fw)
{
	method_brsi_aml010_ctx ctx;
	ACPI_STATUS status;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	/*
	 * AcpiGetDevices() matches the given ID against both _HID and _CID,
	 * so PNP0A08 covers ECAM PCI Express host bridges.
	 * AE_NOT_FOUND means no matching device. Any other failure stops the
	 * check: partial visits are not reported as I/O findings or a pass.
	 */
	status = AcpiGetDevices(HID_ECAM, method_brsi_aml010_walk, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_010: could not enumerate PCIe Root Complex devices "
			"with _HID/_CID %s (%s). The I/O range check was not "
			"completed.",
			HID_ECAM, AcpiFormatException(status));
		return FWTS_OK;
	}
	if (ctx.found == 0) {
		fwts_skipped(fw,
			"AML_010: no PCIe Root Complex with _HID/_CID %s found; "
			"skipping I/O range check.",
			HID_ECAM);
		return FWTS_OK;
	}
	if (ctx.has_io_counter > 0) {
		fwts_warning(fw,
			"AML_010: %u of %u PCIe Root Complex _CRS return I/O "
			"range descriptors. BRS-I says _CRS SHOULD NOT return "
			"I/O ranges (WordIO, DWordIO, QWordIO, IO, FixedIO or "
			"ExtendedIO).",
			ctx.has_io_counter, ctx.found);
		fwts_advice(fw,
			"Legacy PCI I/O BARs are uncommon on modern PCIe devices "
			"and describing I/O space can complicate Root Complex "
			"configuration. Remove I/O descriptors from the Root "
			"Complex _CRS unless a specific device requires them.");
	}
	if (ctx.walk_failed_counter > 0) {
		fwts_warning(fw,
			"AML_010: failed to inspect _CRS of %u of %u PCIe "
			"Root Complex device(s); not treated as "
			"\"does not return I/O range descriptors\".",
			ctx.walk_failed_counter, ctx.found);
	}
	if (ctx.has_io_counter == 0 && ctx.walk_failed_counter == 0) {
		fwts_passed(fw,
			"AML_010: _CRS of %u PCIe Root Complex device(s) "
			"does not return I/O range descriptors.",
			ctx.found);
	}

	return FWTS_OK;
}

static int method_brsi_aml020(fwts_framework *fw)
{
	unsigned int failed_count = 0;
	fwts_list_link *item;
	fwts_list *methods;
	bool found = false;

	if ((methods = fwts_acpi_object_get_names()) == NULL) {
		fwts_warning(fw,
			"AML_020: could not obtain the ACPI namespace name list. "
			"The _PRS/_SRS check was not completed.");
		return FWTS_OK;
	} else {
		fwts_list_foreach(item, methods) {
			char *name = fwts_list_data(char *, item);
			size_t len;
			ACPI_HANDLE handle;
			ACPI_OBJECT_TYPE type;
			ACPI_STATUS status;
			const char *which;

			if (name == NULL)
				continue;

			len = strlen(name);
			if (len < 5)
				continue;

			if (strncmp(name + len - 5, "._PRS", 5) == 0)
				which = "_PRS";
			else if (strncmp(name + len - 5, "._SRS", 5) == 0)
				which = "_SRS";
			else
				continue;

			status = AcpiGetHandle(NULL, name, &handle);
			if (ACPI_FAILURE(status)) {
				failed_count++;
				fwts_log_warning(fw, "AML_020: AcpiGetHandle(%s) failed: %s.",
					name, AcpiFormatException(status));
				continue;
			}

			status = AcpiGetType(handle, &type);
			if (ACPI_FAILURE(status)) {
				failed_count++;
				fwts_log_warning(fw, "AML_020: AcpiGetType(%s) failed: %s.",
					name, AcpiFormatException(status));
				continue;
			}

			/* Skip namespace scopes that happen to end in the same suffix. */
			if (type == ACPI_TYPE_LOCAL_SCOPE)
				continue;

			found = true;
			fwts_log_info(fw, "AML_020: found %s method %s.", which, name);
		}
	}

	if (found) {
		fwts_warning(fw,
			"AML_020: _PRS and/or _SRS methods are implemented. "
			"BRS-I says these methods SHOULD NOT be implemented.");
		fwts_advice(fw,
			"ACPI resource descriptors are typically used for "
			"devices with fixed resource ranges. Flexible resource "
			"assignment via _PRS/_SRS is not supported by most "
			"modern ACPI operating systems. Remove these methods "
			"unless a device truly requires runtime rebalancing. "
			"Note that PCI Interrupt Link devices (PNP0C0F) require "
			"_PRS/_SRS by definition; the usual fix is to use static "
			"GSIs in the _PRT.");
	} else if (failed_count) {
		fwts_warning(fw,
			"AML_020: AcpiGetHandle or AcpiGetType failed for %u "
			"name(s) ending in _PRS/_SRS; not treated as "
			"\"no methods are implemented\".",
			failed_count);
	} else {
		fwts_passed(fw,
			"AML_020: no _PRS or _SRS methods are implemented.");
	}

	return FWTS_OK;
}

typedef struct {
	uint32_t uid;
	int rintc_count;
	int under_sb;
	int under_pr;
	int under_elsewhere;
} method_brsi_aml030_hart;

typedef struct {
	fwts_framework *fw;
	fwts_list harts;
	int uid_missing;
	int uid_not_integer;
	int uid_too_large;
} method_brsi_aml030_ctx;

static method_brsi_aml030_hart *
method_brsi_aml030_hart_add_unique(method_brsi_aml030_ctx *ctx, uint32_t uid)
{
	method_brsi_aml030_hart *hart;
	fwts_list_link *item;
	fwts_list_foreach(item, &ctx->harts) {
		hart = (method_brsi_aml030_hart *)item->data;
		if (hart->uid == uid)
			return hart;
	}

	hart = calloc(1, sizeof(*hart));
	if (hart == NULL || fwts_list_append(&ctx->harts, hart) == NULL) {
		if (hart)
			free(hart);
		return NULL;
	}

	hart->uid = uid;
	return hart;
}

static int method_brsi_aml030_collect_uids(fwts_framework *fw, method_brsi_aml030_ctx *ctx)
{
	uint8_t *data;
	ssize_t length;
	method_brsi_aml030_hart *hart;
	fwts_acpi_madt_rintc *rintc;

	data = mtable->data;
	length = mtable->length;
	if (length < (ssize_t)sizeof(fwts_acpi_table_madt)) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_SIZE",
			"MADT is truncated.");
		return FWTS_ERROR;
	}

	data += sizeof(fwts_acpi_table_madt);
	length -= sizeof(fwts_acpi_table_madt);

	while (length > (ssize_t)sizeof(fwts_acpi_madt_sub_table_header)) {
		fwts_acpi_madt_sub_table_header *hdr =
			(fwts_acpi_madt_sub_table_header *)data;
		ssize_t body;

		if (hdr->length < sizeof(*hdr) || hdr->length > length) {
			fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_SUB_LEN",
				"The MADT subtable header Length is incorrect.");
			return FWTS_ERROR;
		}

		data += sizeof(*hdr);
		length -= sizeof(*hdr);
		body = hdr->length - sizeof(*hdr);

		if (hdr->type == FWTS_MADT_RINTC) {
			if (body < (ssize_t) sizeof(fwts_acpi_madt_rintc)) {
				fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_RINTC",
					"The MADT RINTC subtable header Length is too small.");
				return FWTS_ERROR;
			}
			rintc = (fwts_acpi_madt_rintc* )data;
			if (rintc->flags & (ACPI_MADT_ENABLED | ACPI_MADT_ONLINE_CAPABLE)) {
				hart = method_brsi_aml030_hart_add_unique(ctx, rintc->uid);
				if (!hart) {
					fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_ALLOC",
						"Failed to allocate a per-hart record.");
					return FWTS_OUT_OF_MEMORY;
				}
				hart->rintc_count++;
			}
		}
		data += body;
		length -= body;
	}

	if (length) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_TRAILING",
			"MADT has %zd trailing bytes.",
			length);
		return FWTS_ERROR;
	}

	return FWTS_OK;
}

/*
 * Evaluate `name` under `handle`.
 * Optional `args` / `arg_count` are passed through (used by _SRT).
 *
 * On success:
 *   Integer                      -> *integer = obj->Integer.Value
 *   Buffer named "_GRT"          -> *ret_obj = obj
 */
static ACPI_STATUS method_brsi_eval(
	ACPI_HANDLE handle,
	char *name,
	ACPI_OBJECT *args,
	UINT32 arg_count,
	uint64_t *integer,
	ACPI_OBJECT **ret_obj)
{
	ACPI_BUFFER buf = { ACPI_ALLOCATE_BUFFER, NULL };
	ACPI_OBJECT_LIST arg_list;
	ACPI_OBJECT *obj;
	ACPI_STATUS status;

	if (args && arg_count) {
		arg_list.Count = arg_count;
		arg_list.Pointer = args;
		status = AcpiEvaluateObject(handle, name, &arg_list, &buf);
	} else {
		status = AcpiEvaluateObject(handle, name, NULL, &buf);
	}
	if (ACPI_FAILURE(status))
		return status;

	status = AE_TYPE;
	if (!buf.Pointer)
		return status;

	obj = buf.Pointer;
	if (!strcmp(name, "_GRT")) {
		if (obj->Type == ACPI_TYPE_BUFFER) {
			if (integer)
				*integer = 0;
			if (ret_obj)
				*ret_obj = obj;
			return AE_OK;
		}
	} else if (!strcmp(name, "_DSD")) {
		if (obj->Type == ACPI_TYPE_PACKAGE) {
			if (integer)
				*integer = 0;
			if (ret_obj)
				*ret_obj = obj;
			return AE_OK;
		}
	} else if (obj->Type == ACPI_TYPE_INTEGER) {
		status = AE_OK;
		if (integer)
			*integer = obj->Integer.Value;
		if (ret_obj)
			*ret_obj = NULL;
	}

	free(buf.Pointer);
	return status;
}

static ACPI_STATUS method_brsi_aml030_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml030_ctx *ctx = context;
	method_brsi_aml030_hart *hart;
	ACPI_STATUS status;
	char path[128];
	uint64_t uid;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	method_brsi_acpi_fullname(handle, path, sizeof(path));
	fwts_log_info(ctx->fw, "AML_030: found %s at %s.", HID_CPU, path);

	status = method_brsi_eval(handle, "_UID", NULL, 0, &uid, NULL);
	if (status == AE_NOT_FOUND) {
		fwts_log_error(ctx->fw,
			"AML_030: per-hart object at %s has no _UID.",
			path);
		ctx->uid_missing++;
		return AE_OK;
	} else if (status == AE_TYPE) {
		fwts_log_error(ctx->fw,
			"AML_030: _UID of per-hart object at %s is not an Integer.",
			path);
		ctx->uid_not_integer++;
		return AE_OK;
	} else if (ACPI_FAILURE(status)) {
		fwts_log_error(ctx->fw,
			"AML_030: failed to evaluate _UID for per-hart object at %s.",
			path);
		return status;
	}

	if (uid > UINT32_MAX) {
		fwts_log_error(ctx->fw,
			"AML_030: _UID 0x%" PRIx64 " of per-hart object at %s exceeds 32 bits.",
			uid, path);
		ctx->uid_too_large++;
		return AE_OK;
	}

	hart = method_brsi_aml030_hart_add_unique(ctx, uid);
	if (!hart) {
		fwts_log_error(ctx->fw,
			"AML_030: failed to allocate a per-hart record for %s.",
			path);
		return AE_NO_MEMORY;
	}

	if (strncmp(path, "\\_SB_.", 6) == 0)
		hart->under_sb++;
	else if (strncmp(path, "\\_PR_.", 6) == 0)
		hart->under_pr++;
	else
		hart->under_elsewhere++;

	return AE_OK;
}

static int method_brsi_aml030(fwts_framework *fw)
{
	method_brsi_aml030_ctx ctx;
	method_brsi_aml030_hart *hart;
	fwts_list_link *item;
	ACPI_STATUS status;
	int under_elsewhere = 0;
	int under_pr = 0;
	int under_sb = 0;
	int rintc_count = 0;
	int multi_rintc = 0;
	int multi_aml = 0;
	int no_rintc = 0;
	int no_aml = 0;
	int ns;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	if (fwts_acpi_find_table(fw, "APIC", 0, &mtable) != FWTS_OK) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_FIND",
			"Cannot find ACPI MADT tables.");
		return FWTS_OK;
	}

	if (!mtable || mtable->length == 0) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_NO_MADT",
			"Required ACPI MADT (APIC) table not found");
		return FWTS_OK;
	}

	fwts_list_init(&ctx.harts);
	if (method_brsi_aml030_collect_uids(fw, &ctx) != FWTS_OK) {
		fwts_list_free_items(&ctx.harts, free);
		return FWTS_OK;
	}

	status = AcpiGetDevices(HID_CPU, method_brsi_aml030_walk, &ctx, NULL);
	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND)
		status = AcpiWalkNamespace(ACPI_TYPE_PROCESSOR, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX,
			method_brsi_aml030_walk, NULL, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_030: could not enumerate per-hart " HID_CPU
			" or Processor() objects (%s). "
			"The per-hart check was not completed.",
			AcpiFormatException(status));
		fwts_list_free_items(&ctx.harts, free);
		return FWTS_OK;
	}
	if (ctx.uid_missing || ctx.uid_not_integer || ctx.uid_too_large) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_UID",
			"Per-hart " HID_CPU " and Processor() objects must "
			"return an Integer _UID that fits in the 32-bit MADT "
			"RINTC UID (%d with no _UID, %d whose _UID is not an "
			"Integer, %d whose _UID exceeds 32 bits).",
			ctx.uid_missing, ctx.uid_not_integer, ctx.uid_too_large);
		fwts_list_free_items(&ctx.harts, free);
		return FWTS_OK;
	}

	fwts_list_foreach(item, &ctx.harts) {
		hart = (method_brsi_aml030_hart *)(item->data);
		ns = hart->under_sb + hart->under_pr + hart->under_elsewhere;
		under_sb += hart->under_sb;
		under_pr += hart->under_pr;
		under_elsewhere += hart->under_elsewhere;

		no_rintc += hart->rintc_count == 0 ? 1 : 0;
		multi_rintc += hart->rintc_count > 1 ? 1 : 0;
		no_aml += ns == 0 ? 1 : 0;
		multi_aml += ns > 1 ? 1 : 0;

		rintc_count++;
	}

	if (no_rintc || no_aml || multi_rintc || multi_aml) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_MATCH",
			"Per-hart objects are not a one-to-one match with "
			"applicable MADT RINTC entries (Enabled or Online "
			"Capable): %d with no RINTC, %d RINTC entr%s with no "
			"AML object, %d UID%s with more than one RINTC, "
			"%d UID%s with more than one AML object.",
			no_rintc, no_aml, no_aml == 1 ? "y" : "ies",
			multi_rintc, multi_rintc == 1 ? "" : "s",
			multi_aml, multi_aml == 1 ? "" : "s");
	} else if (under_pr || under_elsewhere) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_030_SB",
			"Per-hart %s objects must be under \\_SB, "
			"not deprecated \\_PR (%d under \\_PR, %d elsewhere, "
			"%d under \\_SB).",
			HID_CPU, under_pr, under_elsewhere, under_sb);
	} else if (rintc_count == 0) {
		fwts_skipped(fw,
			"AML_030: no applicable MADT RINTC entries and no %s "
			"per-hart objects were found.",
			HID_CPU);
	} else {
		fwts_passed(fw,
			"AML_030: %d %s per-hart object(s) under \\_SB match "
			"%d applicable MADT RINTC entr%s one-to-one.",
			under_sb, HID_CPU, rintc_count,
			rintc_count == 1 ? "y" : "ies");
	}

	fwts_list_free_items(&ctx.harts, free);
	return FWTS_OK;
}


typedef struct {
	fwts_framework *fw;
	unsigned int harts;
	unsigned int with_cpc;
	unsigned int legacy;
	unsigned int failed;
	unsigned int unsupported_rev;
} method_brsi_aml040_ctx;

/*
 * Parse an AML Generic Register Descriptor Buffer into a GAS.
 * A NULL register is SystemMemory with width/offset/access/address all 0.
 */
static bool method_brsi_parse_generic_reg(
	const ACPI_OBJECT *obj,
	fwts_acpi_gas *gas,
	bool *is_null)
{
	uint8_t *p;

	if (obj == NULL || obj->Type != ACPI_TYPE_BUFFER ||
	    obj->Buffer.Pointer == NULL ||
	    obj->Buffer.Length < AML_GENERIC_REG_MIN_LEN)
		return false;

	p = obj->Buffer.Pointer;
	if (p[0] != AML_GENERIC_REG_DESC)
		return false;

	memcpy(gas, p + 3, sizeof(*gas));
	*is_null = (gas->address_space_id == 0 &&
		    gas->register_bit_width == 0 &&
		    gas->register_bit_offset == 0 &&
		    gas->access_width == 0 &&
		    gas->address == 0);
	return true;
}

static bool method_brsi_aml040_cpc_perf_usable(
	fwts_framework *fw,
	const char *path,
	const char *field,
	const ACPI_OBJECT *obj)
{
	fwts_acpi_gas gas;
	bool is_null = true;

	if (obj->Type == ACPI_TYPE_INTEGER) {
		if (obj->Integer.Value == 0) {
			fwts_log_error(fw,
				"AML_040: %s.%s is Integer 0 (unsupported).",
				path, field);
			return false;
		}
		fwts_log_info(fw,
			"AML_040: %s.%s = Integer 0x%" PRIx64 ".",
			path, field, (uint64_t)obj->Integer.Value);
		return true;
	}

	if (!method_brsi_parse_generic_reg(obj, &gas, &is_null) || is_null) {
		fwts_log_error(fw,
			"AML_040: %s.%s is missing, malformed or a NULL "
			"register.",
			path, field);
		return false;
	}

	fwts_log_info(fw,
		"AML_040: %s.%s register space=0x%" PRIx8
		" width=%u addr=0x%" PRIx64 ".",
		path, field, gas.address_space_id,
		gas.register_bit_width, (uint64_t)gas.address);
	return true;
}

static bool method_brsi_aml040_cpc_reg_usable(
	fwts_framework *fw,
	const char *path,
	const char *field,
	const ACPI_OBJECT *obj)
{
	fwts_acpi_gas gas;
	bool is_null = true;

	if (!method_brsi_parse_generic_reg(obj, &gas, &is_null)) {
		fwts_log_error(fw,
			"AML_040: %s.%s is not a Generic Register Descriptor.",
			path, field);
		return false;
	}
	if (is_null) {
		fwts_log_error(fw,
			"AML_040: %s.%s is a NULL register; OSPM cannot use it.",
			path, field);
		return false;
	}

	fwts_log_info(fw,
		"AML_040: %s.%s register space=0x%" PRIx8
		" width=%u addr=0x%" PRIx64 ".",
		path, field, gas.address_space_id,
		gas.register_bit_width, (uint64_t)gas.address);

	/*
	 * RISC-V FFH: FFixedHW descriptors must use Table 5/6 encoding
	 * (SBI CPPC type 0x1 or CSR type 0x2). Other spaces (SystemMemory)
	 * are allowed by ACPI and not forbidden by BRS AML_040.
	 */
	if (gas.address_space_id == ACPI_ADR_SPACE_FFH) {
		uint64_t addr = gas.address;
		uint8_t type = (addr >> 60) & 0xf;
		uint32_t mid = (addr >> 32) & 0xfffffff;

		if (gas.register_bit_width != 64 ||
		    gas.register_bit_offset != 0 ||
		    gas.access_width != 4) {
			fwts_log_error(fw,
				"AML_040: %s.%s FFixedHW descriptor must be "
				"64-bit, offset 0, AccessSize QWord.",
				path, field);
			return false;
		}
		if (mid != 0) {
			fwts_log_error(fw,
				"AML_040: %s.%s FFixedHW bits[59:32] must be 0.",
				path, field);
			return false;
		}
		if (type != CPPC_FFH_TYPE_SBI && type != CPPC_FFH_TYPE_CSR) {
			fwts_log_error(fw,
				"AML_040: %s.%s FFixedHW type 0x%x is reserved "
				"(want 0x1 SBI CPPC or 0x2 CSR).",
				path, field, type);
			return false;
		}
		if (type == CPPC_FFH_TYPE_CSR && ((addr >> 12) & 0xfffff) != 0) {
			fwts_log_error(fw,
				"AML_040: %s.%s CSR FFixedHW bits[31:12] "
				"must be 0.",
				path, field);
			return false;
		}
	}

	return true;
}

static ACPI_STATUS method_brsi_aml040_cpc_check(
	method_brsi_aml040_ctx *ctx,
	ACPI_HANDLE handle,
	const char *path)
{
	const ACPI_OBJECT *auto_sel;
	ACPI_BUFFER buf = { ACPI_ALLOCATE_BUFFER, NULL };
	uint64_t nent, rev, expected = 0;
	fwts_framework *fw = ctx->fw;
	bool is_null = true;
	ACPI_STATUS status;
	ACPI_OBJECT *obj;
	fwts_acpi_gas gas;

	status = AcpiEvaluateObject(handle, "_CPC", NULL, &buf);
	if (status == AE_NOT_FOUND) {
		return AE_OK;
	} else if (ACPI_FAILURE(status)) {
		fwts_log_warning(fw,
			"AML_040: %s._CPC failed to evaluate (%s).",
			path, AcpiFormatException(status));
		return status;
	}

	obj = buf.Pointer;
	if (!obj)
		goto FAILED;

	if (obj->Type != ACPI_TYPE_PACKAGE || obj->Package.Count < 2) {
		fwts_log_error(fw,
			"AML_040: %s._CPC is not a usable Package (type %u, "
			"count=%u); see the generic method _CPC test.",
			path, obj->Type, obj->Type == ACPI_TYPE_PACKAGE ?
				obj->Package.Count : 0);
		goto FAILED;
	}

	if (obj->Package.Elements[CPC_IDX_NUM_ENTRIES].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_040: %s._CPC NumEntries is not an Integer (type %u).",
			path, obj->Package.Elements[CPC_IDX_NUM_ENTRIES].Type);
		goto FAILED;
	}

	if (obj->Package.Elements[CPC_IDX_REVISION].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_040: %s._CPC Revision is not an Integer (type %u).",
			path, obj->Package.Elements[CPC_IDX_REVISION].Type);
		goto FAILED;
	}

	nent = obj->Package.Elements[CPC_IDX_NUM_ENTRIES].Integer.Value;
	rev = obj->Package.Elements[CPC_IDX_REVISION].Integer.Value ;

	if (nent != obj->Package.Count) {
		fwts_log_error(fw,
			"AML_040: %s._CPC NumEntries (%" PRIu64 ") does not match "
			"the package count (%u).",
			path, nent, obj->Package.Count);
		goto FAILED;
	} else {
		fwts_log_info(fw,
			"AML_040: %s._CPC revision=%" PRIu64 " entries=%" PRIu64
			" (package count %u).",
			path, rev, nent, obj->Package.Count);
	}

	if (rev < CPPC_V2_REV) {
		fwts_log_error(fw,
			"AML_040: %s._CPC revision %" PRIu64
			" is below 2. Linux does not support this _CPC revision.",
			path, rev);
		ctx->unsupported_rev++;
		free(buf.Pointer);
		return AE_OK;
	} else if (rev == CPPC_V2_REV)
		expected = CPPC_V2_NUM_ENT;
	else if (rev == CPPC_V3_REV)
		expected = CPPC_V3_NUM_ENT;
	else if (rev >= CPPC_V4_REV)
		expected = CPPC_V4_NUM_ENT;

	if (rev > CPPC_V4_REV) {
		if (expected && nent <= expected) {
			fwts_log_error(fw,
				"AML_040: %s._CPC revision %" PRIu64
				" has %" PRIu64 " entries. A revision newer than 4 "
				"must contain more than %u entries.",
				path, rev, nent, CPPC_V4_NUM_ENT);
			goto FAILED;
		}
	} else {
		if (expected && nent != expected) {
			fwts_log_error(fw,
				"AML_040: %s._CPC revision %" PRIu64
				" has %" PRIu64 " entries, expected %" PRIu64 ".",
				path, rev, nent, expected);
			goto FAILED;
		}
	}

	/* Required fields go up to the Delivered counter (index 14). */
	if (obj->Package.Count < CPC_IDX_DELIVERED_CTR) {
		fwts_log_error(fw,
			"AML_040: %s._CPC package too short (count=%u, need >%u) "
			"to contain Highest/Nominal/LowestNonlinear/LowestPerformance "
			"and the Reference/Delivered counter registers.",
			path, obj->Package.Count, CPC_IDX_DELIVERED_CTR);
		goto FAILED;
	}

	if (!method_brsi_aml040_cpc_perf_usable(fw, path, "HighestPerformance",
		&obj->Package.Elements[CPC_IDX_HIGHEST_PERF]))
		goto FAILED;
	if (!method_brsi_aml040_cpc_perf_usable(fw, path, "NominalPerformance",
		&obj->Package.Elements[CPC_IDX_NOMINAL_PERF]))
		goto FAILED;
	if (!method_brsi_aml040_cpc_perf_usable(fw, path, "LowestNonlinearPerformance",
		&obj->Package.Elements[CPC_IDX_LOW_NONLINEAR_PERF]))
		goto FAILED;
	if (!method_brsi_aml040_cpc_perf_usable(fw, path, "LowestPerformance",
		&obj->Package.Elements[CPC_IDX_LOWEST_PERF]))
		goto FAILED;
	if (!method_brsi_aml040_cpc_reg_usable(fw, path,
		"ReferencePerformanceCounterRegister",
		&obj->Package.Elements[CPC_IDX_REF_CTR]))
		goto FAILED;
	if (!method_brsi_aml040_cpc_reg_usable(fw, path,
		"DeliveredPerformanceCounterRegister",
		&obj->Package.Elements[CPC_IDX_DELIVERED_CTR]))
		goto FAILED;

	/*
	 * A NULL Autonomous Selection Enable register means the platform
	 * has no autonomous mode, so OSPM writes Desired Performance.
	 * A real register means autonomous mode is provided, and that
	 * control set must be usable. Do not read the register value.
	 */
	auto_sel = &obj->Package.Elements[CPC_IDX_AUTO_SEL];

	if (!method_brsi_parse_generic_reg(auto_sel, &gas, &is_null)) {
		fwts_log_error(fw,
			"AML_040: %s.AutonomousSelectionEnable is not a "
			"Generic Register Descriptor.",
			path);
		goto FAILED;
	}
	if (is_null) {
		if (!method_brsi_aml040_cpc_reg_usable(fw, path,
			"DesiredPerformanceRegister",
			&obj->Package.Elements[CPC_IDX_DESIRED_PERF]))
			goto FAILED;
	} else if (!method_brsi_aml040_cpc_reg_usable(fw, path,
			"AutonomousSelectionEnable", auto_sel) ||
		   !method_brsi_aml040_cpc_reg_usable(fw, path,
			"MinimumPerformanceRegister",
			&obj->Package.Elements[CPC_IDX_MIN_PERF]) ||
		   !method_brsi_aml040_cpc_reg_usable(fw, path,
			"MaximumPerformanceRegister",
			&obj->Package.Elements[CPC_IDX_MAX_PERF]) ||
		   !method_brsi_aml040_cpc_reg_usable(fw, path,
			"AutonomousActivityWindowRegister",
			&obj->Package.Elements[CPC_IDX_AUTO_ACT_WINDOW]) ||
		   !method_brsi_aml040_cpc_reg_usable(fw, path,
			"EnergyPerformancePreferenceRegister",
			&obj->Package.Elements[CPC_IDX_ENERGY_PERF])) {
		goto FAILED;
	}

	ctx->with_cpc++;
	free(buf.Pointer);
	return AE_OK;
FAILED:
	ctx->failed++;
	free(buf.Pointer);
	return AE_OK;
}

static ACPI_STATUS method_brsi_aml040_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml040_ctx *ctx = context;
	char device_path[128];
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	ctx->harts++;
	method_brsi_acpi_fullname(handle, device_path, sizeof(device_path));

	fwts_log_info(ctx->fw, "AML_040: found per-hart device %s.",
		device_path);

	status = method_brsi_aml040_cpc_check(ctx, handle, device_path);
	if (status == AE_NOT_FOUND) {
		ACPI_HANDLE pct_handle = NULL;
		ACPI_HANDLE pss_handle = NULL;
		ACPI_HANDLE ppc_handle = NULL;

		if ((ACPI_SUCCESS(AcpiGetHandle(handle, "_PCT", &pct_handle)) &&
		     pct_handle) ||
		    (ACPI_SUCCESS(AcpiGetHandle(handle, "_PSS", &pss_handle)) &&
		     pss_handle) ||
		    (ACPI_SUCCESS(AcpiGetHandle(handle, "_PPC", &ppc_handle)) &&
		     ppc_handle)) {
			ctx->legacy++;
			fwts_log_error(ctx->fw,
				"AML_040: %s has no _CPC but has _PCT, _PSS, "
				"or _PPC.",
				device_path);
		}
	}

	return status;
}

/* OSC_SB_CPCV2_SUPPORT / OSC_SB_PCLPI_SUPPORT from Linux include/linux/acpi.h */
#define OSC_SB_CPCV2_SUPPORT	0x00000040
#define OSC_SB_PCLPI_SUPPORT	0x00000080

/*
 * \_SB._OSC return status DWORD (ACPI 6.6 §6.2.12).
 * Same values as Linux include/linux/acpi.h.
 * Bit 0, OSC_QUERY_ENABLE, is the query flag this call sets.
 * Firmware may echo it or clear it. It is not an error.
 */
#define OSC_QUERY_ENABLE		0x00000001
#define OSC_REQUEST_ERROR		0x00000002
#define OSC_INVALID_UUID_ERROR		0x00000004
#define OSC_INVALID_REVISION_ERROR	0x00000008
#define OSC_CAPABILITIES_MASK_ERROR	0x00000010

/* Platform-Wide OSPM Capabilities _OSC UUID: 0811B06E-4A27-44F9-8D60-3CBBC22E7B48 */
static uint8_t osc_ospm_uuid[16] = {
	0x6e, 0xb0, 0x11, 0x08, 0x27, 0x4a, 0xf9, 0x44,
	0x8d, 0x60, 0x3c, 0xbb, 0xc2, 0x2e, 0x7b, 0x48
};

/*
 * One \_SB._OSC evaluation.
 * FWTS_TRUE: status DWORD is usable; *status_dw and *caps_out are set.
 *   Capabilities-masked may still be set.
 * FWTS_FALSE: \_SB._OSC is absent.
 * FWTS_BOOL_ERROR: support could not be determined. fwts_warning
 *   has already been called.
 * phase is "query" or "negotiation".
 */
static fwts_bool method_brsi_eval_osc(
	fwts_framework *fw,
	const char *tag,
	const char *what,
	const char *phase,
	uint32_t dword0,
	uint32_t cap,
	uint32_t *status_dw,
	uint32_t *caps_out)
{
	ACPI_STATUS status;
	ACPI_OBJECT args[4];
	ACPI_OBJECT_LIST arg_list = { 4, args };
	ACPI_BUFFER buf = { ACPI_ALLOCATE_BUFFER, NULL };
	ACPI_OBJECT *ret;
	uint32_t cap_in[2] = { dword0, cap };
	uint32_t err;

	args[0].Type = ACPI_TYPE_BUFFER;
	args[0].Buffer.Length = 16;
	args[0].Buffer.Pointer = (uint8_t *)osc_ospm_uuid;

	args[1].Type = ACPI_TYPE_INTEGER;
	args[1].Integer.Value = 1;		/* Revision */

	args[2].Type = ACPI_TYPE_INTEGER;
	args[2].Integer.Value = 2;		/* Count of capabilities DWORDs */

	args[3].Type = ACPI_TYPE_BUFFER;
	args[3].Buffer.Length = sizeof(cap_in);
	args[3].Buffer.Pointer = (uint8_t *)cap_in;

	status = AcpiEvaluateObject(NULL, "\\_SB._OSC", &arg_list, &buf);
	if (status == AE_NOT_FOUND) {
		fwts_log_error(fw,
			"%s: \\_SB._OSC is not present; "
			"%s was not acknowledged.",
			tag, what);
		if (buf.Pointer)
			free(buf.Pointer);
		return FWTS_FALSE;
	}
	if (ACPI_FAILURE(status)) {
		fwts_warning(fw,
			"%s: \\_SB._OSC %s evaluation failed (%s); "
			"%s support could not be determined.",
			tag, phase, AcpiFormatException(status), what);
		if (buf.Pointer)
			free(buf.Pointer);
		return FWTS_BOOL_ERROR;
	}
	if (!buf.Pointer) {
		fwts_warning(fw,
			"%s: \\_SB._OSC %s did not return a status DWORD; "
			"%s support could not be determined.",
			tag, phase, what);
		return FWTS_BOOL_ERROR;
	}

	ret = buf.Pointer;
	if (ret->Type != ACPI_TYPE_BUFFER ||
	    ret->Buffer.Length < 8 ||
	    !ret->Buffer.Pointer) {
		fwts_warning(fw,
			"%s: \\_SB._OSC %s did not return a status DWORD; "
			"%s support could not be determined.",
			tag, phase, what);
		free(buf.Pointer);
		return FWTS_BOOL_ERROR;
	}

	err = ((uint32_t *)ret->Buffer.Pointer)[0];
	*caps_out = ((uint32_t *)ret->Buffer.Pointer)[1];
	*status_dw = err;
	free(buf.Pointer);

	if (err & (OSC_REQUEST_ERROR | OSC_INVALID_UUID_ERROR |
		   OSC_INVALID_REVISION_ERROR)) {
		if (err & OSC_INVALID_UUID_ERROR)
			fwts_log_error(fw,
				"%s: \\_SB._OSC %s status 0x%x: unrecognized UUID.",
				tag, phase, err);
		if (err & OSC_INVALID_REVISION_ERROR)
			fwts_log_error(fw,
				"%s: \\_SB._OSC %s status 0x%x: unrecognized revision.",
				tag, phase, err);
		if (err & OSC_REQUEST_ERROR)
			fwts_log_error(fw,
				"%s: \\_SB._OSC %s status 0x%x: request failed.",
				tag, phase, err);
		fwts_warning(fw,
			"%s: \\_SB._OSC %s status 0x%x is not a %s "
			"acknowledgement.",
			tag, phase, err, what);
		fwts_advice(fw,
			"\\_SB._OSC must accept the System Bus UUID "
			"and revision 1. Status bits 1 (request "
			"error), 2 (unrecognized UUID), and 3 "
			"(unrecognized revision) invalidate the "
			"returned capability bits.");
		return FWTS_BOOL_ERROR;
	}

	if (err & OSC_CAPABILITIES_MASK_ERROR) {
		fwts_log_info(fw,
			"%s: \\_SB._OSC %s masked %s bits "
			"(status 0x%x, requested 0x%x, granted 0x%x).",
			tag, phase, what, err, cap, *caps_out & cap);
	}

	return FWTS_TRUE;
}

/*
 * Negotiate a set of \_SB._OSC capability bits (ACPI 6.6 §6.2.12).
 * Query with OSC_QUERY_ENABLE. While Capabilities Masked is set and
 * the platform has dropped some requested bits, query again with the
 * bits it left set. Then evaluate once with the query flag clear so
 * that set can take effect. That call can change platform state.
 * A query that grants nothing is not committed.
 *
 * *granted is the final set, always written. It is a subset of request,
 * and may be 0.
 * FWTS_TRUE: negotiation finished.
 * FWTS_FALSE: \_SB._OSC is absent.
 * FWTS_BOOL_ERROR: the method exists but the result could not be
 * determined. fwts_warning has already been called.
 * Compare with FWTS_TRUE / FWTS_FALSE. FWTS_BOOL_ERROR is -1.
 *
 * request: capability bits to offer (DWORD 2)
 * granted: final bits still set after negotiation
 * tag:     "AML_040" or "AML_050"
 * what:    "CPPC v2" or "LPI"
 */
static fwts_bool method_brsi_negotiate_osc(
	fwts_framework *fw,
	uint32_t request,
	uint32_t *granted,
	const char *tag,
	const char *what)
{
	fwts_bool result;
	uint32_t current = request;
	uint32_t err = 0;
	uint32_t caps = 0;

	*granted = 0;

	while (current) {
		result = method_brsi_eval_osc(fw, tag, what, "query",
			OSC_QUERY_ENABLE, current, &err, &caps);
		if (result != FWTS_TRUE)
			return result;

		caps &= current;
		if (caps == current)
			break;
		current = caps;
	}

	if (current == 0) {
		fwts_log_info(fw,
			"%s: \\_SB._OSC query granted no %s capabilities "
			"(requested 0x%x).",
			tag, what, request);
		return FWTS_TRUE;
	}

	result = method_brsi_eval_osc(fw, tag, what, "negotiation",
		0, current, &err, &caps);
	if (result != FWTS_TRUE)
		return result;

	*granted = caps & current;

	fwts_log_info(fw,
		"%s: \\_SB._OSC negotiated %s capabilities 0x%x "
		"(requested 0x%x).",
		tag, what, *granted, request);
	return FWTS_TRUE;
}

static int method_brsi_aml040(fwts_framework *fw)
{
	method_brsi_aml040_ctx ctx;
	ACPI_STATUS status;
	fwts_bool osc;
	uint32_t granted = 0;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	osc = method_brsi_negotiate_osc(fw,
			OSC_SB_CPCV2_SUPPORT, &granted, "AML_040", "CPPC v2");

	status = AcpiGetDevices(HID_CPU, method_brsi_aml040_walk, &ctx, NULL);
	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND)
		status = AcpiWalkNamespace(ACPI_TYPE_PROCESSOR, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX,
			  method_brsi_aml040_walk, NULL, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_040: could not enumerate per-hart " HID_CPU
			" or Processor() objects (%s). "
			"The _CPC check was not completed.",
			AcpiFormatException(status));
		return FWTS_OK;
	}

	if (osc != FWTS_BOOL_ERROR && ((granted & OSC_SB_CPCV2_SUPPORT) == 0) &&
	    ctx.with_cpc > 0 && !ctx.failed) {
		fwts_warning(fw,
			"AML_040: CPPC v2 objects are present but \\_SB._OSC "
			"did not acknowledge the corresponding capability "
			"bit (0x%x). Linux may ignore them.",
			OSC_SB_CPCV2_SUPPORT);
		fwts_advice(fw,
			"Set the CPPC v2 bit in the capabilities returned by "
			"\\_SB._OSC if the platform intends the OS to use it.");
	}


	if (ctx.harts == 0) {
		fwts_skipped(fw,
			"AML_040: no per-hart " HID_CPU " or Processor() "
			"objects were found. The CPPC check was not performed.");
	}

	if (ctx.failed) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_040_CPC",
			"%u of %u per-hart object(s) have a malformed or "
			"invalid _CPC implementation.",
			ctx.failed, ctx.harts);
	}

	if (ctx.unsupported_rev) {
		fwts_warning(fw,
			"AML_040: %u of %u per-hart object(s) have _CPC revision "
			"below 2. Linux does not support _CPC revision 1.",
			ctx.unsupported_rev, ctx.harts);
	}

	if (ctx.legacy)
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_040_PSTATE",
			"%u per-hart object(s) have no _CPC but have "
			"_PCT, _PSS, or _PPC.",
			ctx.legacy);

	if (ctx.harts == 0 || ctx.failed || ctx.unsupported_rev || ctx.legacy)
		return FWTS_OK;

	if (ctx.with_cpc == 0) {
		if (no_os_perf_ctrl)
			fwts_skipped(fw,
				"AML_040: --brs-i-no-os-perf-ctrl specified; "
				"platform does not support OS-directed "
				"performance control.");
		else
			fwts_warning(fw,
				"AML_040: no usable _CPC found. If the platform "
				"does not support OS-directed performance control, "
				"re-run with --brs-i-no-os-perf-ctrl.");
	} else
		fwts_passed(fw,
			"AML_040: %u per-hart object(s) expose usable "
			"CPPC (_CPC).",
			ctx.with_cpc);

	return FWTS_OK;
}

typedef struct {
	fwts_framework *fw;
	unsigned int harts;
	unsigned int containers;
	unsigned int processors;
	unsigned int absent;
	unsigned int legacy;
	unsigned int failed;
} method_brsi_aml050_ctx;

static bool method_brsi_aml050_sbi_suspend_state_is_valid(uint32_t state)
{
	if (state > SBI_HSM_SUSPEND_RET_DEFAULT &&
	    state < SBI_HSM_SUSPEND_RET_PLATFORM)
		return false;

	if (state > SBI_HSM_SUSPEND_NON_RET_DEFAULT &&
	    state < SBI_HSM_SUSPEND_NON_RET_PLATFORM)
		return false;

	return true;
}

static bool method_brsi_aml050_lpi_entry_ok(
	fwts_framework *fw,
	const char *path,
	unsigned int state,
	const ACPI_OBJECT *obj)
{
	fwts_acpi_gas gas;
	bool is_null = true;
	uint64_t addr;
	uint8_t type;
	uint32_t mid;
	uint32_t suspend_type;

	if (obj->Type == ACPI_TYPE_INTEGER) {
		fwts_log_info(fw,
			"AML_050: %s._LPI state %u Entry Method = Integer 0x%"
			PRIx64 ".",
			path, state, (uint64_t)obj->Integer.Value);
		return true;
	}

	if (!method_brsi_parse_generic_reg(obj, &gas, &is_null) || is_null) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u Entry Method is missing, "
			"malformed or a NULL register.",
			path, state);
		return false;
	}

	fwts_log_info(fw,
		"AML_050: %s._LPI state %u Entry Method space=0x%" PRIx8
		" width=%u addr=0x%" PRIx64 ".",
		path, state, gas.address_space_id,
		gas.register_bit_width, (uint64_t)gas.address);

	if (gas.address_space_id != ACPI_ADR_SPACE_FFH)
		return true;

	addr = gas.address;
	type = (addr >> 60) & 0xf;
	mid = (addr >> 32) & 0xfffffff;
	suspend_type = addr & 0xffffffff;

	if (gas.register_bit_width != 64 ||
	    gas.register_bit_offset != 0 ||
	    gas.access_width != 4) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u FFixedHW Entry Method "
			"must be 64-bit, offset 0, AccessSize QWord.",
			path, state);
		return false;
	}
	if (mid != 0) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u FFixedHW bits[59:32] "
			"must be 0.",
			path, state);
		return false;
	}
	if (type == LPI_FFH_TYPE_WFI) {
		if (suspend_type != 0) {
			fwts_log_error(fw,
				"AML_050: %s._LPI state %u WFI Entry Method "
				"bits[31:0] must be 0.",
				path, state);
			return false;
		}
		return true;
	}
	if (type != LPI_FFH_TYPE_SBI_HSM) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u FFixedHW type 0x%x is "
			"reserved.",
			path, state, type);
		return false;
	}

	if (!method_brsi_aml050_sbi_suspend_state_is_valid(suspend_type)) {
		fwts_log_error(fw,
			"AML_050: SBI suspend type 0x%" PRIx32
			" is reserved or invalid.", suspend_type);
		return false;
	}

	return true;
}

static bool method_brsi_aml050_lpi_state_ok(
	fwts_framework *fw,
	const char *path,
	unsigned int state,
	const ACPI_OBJECT *pkg,
	bool *enabled)
{
	char *name;
	uint64_t arch, minresidency, wakelatency, flag;

	*enabled = false;

	if (pkg->Type != ACPI_TYPE_PACKAGE ||
	    pkg->Package.Count <= LPI_ST_NAME) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u is not a usable Package "
			"(type %u, count=%u, need > %u).",
			path, state, pkg->Type,
			pkg->Type == ACPI_TYPE_PACKAGE ? pkg->Package.Count : 0,
			LPI_ST_NAME);
		return false;
	}

	if (pkg->Package.Elements[LPI_ST_ARCH_FLAGS].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u Arch. Context Lost Flags "
			"is not an Integer (type %u).",
			path, state,
			pkg->Package.Elements[LPI_ST_ARCH_FLAGS].Type);
		return false;
	}
	if (pkg->Package.Elements[LPI_ST_MIN_RESIDENCY].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u MinResidency is not an "
			"Integer (type %u).",
			path, state,
			pkg->Package.Elements[LPI_ST_MIN_RESIDENCY].Type);
		return false;
	}
	if (pkg->Package.Elements[LPI_ST_WAKE_LATENCY].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u WakeLatency is not an "
			"Integer (type %u).",
			path, state,
			pkg->Package.Elements[LPI_ST_WAKE_LATENCY].Type);
		return false;
	}
	if (pkg->Package.Elements[LPI_ST_FLAGS].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u Flags is not an Integer "
			"(type %u).",
			path, state,
			pkg->Package.Elements[LPI_ST_FLAGS].Type);
		return false;
	}
	if (pkg->Package.Elements[LPI_ST_NAME].Type != ACPI_TYPE_STRING ||
	    pkg->Package.Elements[LPI_ST_NAME].String.Pointer == NULL) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u Name is not a valid String "
			"(type %u).",
			path, state,
			pkg->Package.Elements[LPI_ST_NAME].Type);
		return false;
	}

	arch = pkg->Package.Elements[LPI_ST_ARCH_FLAGS].Integer.Value;
	minresidency = pkg->Package.Elements[LPI_ST_MIN_RESIDENCY].Integer.Value;
	wakelatency = pkg->Package.Elements[LPI_ST_WAKE_LATENCY].Integer.Value;
	flag = pkg->Package.Elements[LPI_ST_FLAGS].Integer.Value;
	name = pkg->Package.Elements[LPI_ST_NAME].String.Pointer;
	*enabled = (flag & LPI_ST_FLAG_ENABLED) != 0;

	fwts_log_info(fw,
		"AML_050: %s._LPI state %u Name=%s MinResidency=%" PRIu64" WakeLatency=%"
		PRIu64 " Flags=0x%" PRIx64 " ArchFlags=0x%" PRIx64 ".",
		path, state, name, minresidency, wakelatency, flag, arch);

	if (arch & LPI_ARCH_FLAGS_RESERVED_MASK) {
		fwts_log_error(fw,
			"AML_050: %s._LPI state %u Arch. Context Lost Flags 0x%" PRIx64
			" has reserved bits set (RISC-V allows only bit 0).",
			path, state, arch);
		return false;
	}

	return method_brsi_aml050_lpi_entry_ok(fw, path, state,
			&pkg->Package.Elements[LPI_ST_ENTRY_METHOD]);
}

static ACPI_STATUS method_brsi_aml050_lpi_eval(
	method_brsi_aml050_ctx *ctx,
	ACPI_HANDLE handle,
	const char *path,
	bool *usable)
{
	fwts_framework *fw = ctx->fw;
	ACPI_BUFFER buf = { ACPI_ALLOCATE_BUFFER, NULL };
	ACPI_OBJECT *obj;
	ACPI_STATUS status;
	uint64_t rev, count,levelid;
	unsigned int i;
	bool saw_enabled = false;

	*usable = false;

	status = AcpiEvaluateObject(handle, "_LPI", NULL, &buf);
	if (status == AE_NOT_FOUND)
		return status;
	else if (ACPI_FAILURE(status)) {
		fwts_log_warning(fw,
			"AML_050: %s._LPI failed to evaluate (%s).",
			path, AcpiFormatException(status));
		return status;
	}

	obj = buf.Pointer;
	if (!obj)
		goto FAILED;

	if (obj->Type != ACPI_TYPE_PACKAGE ||
	    obj->Package.Count < LPI_STATE_FIRST + 1) {
		fwts_log_error(fw,
			"AML_050: %s._LPI is not a usable Package; see the "
			"generic method _LPI test.",
			path);
		goto FAILED;
	}

	if (obj->Package.Elements[LPI_IDX_REVISION].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI Revision is not an Integer (type %u).",
			path, obj->Package.Elements[LPI_IDX_REVISION].Type);
		goto FAILED;
	}
	if (obj->Package.Elements[LPI_IDX_COUNT].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI Count is not an Integer (type %u).",
			path, obj->Package.Elements[LPI_IDX_COUNT].Type);
		goto FAILED;
	}

	if (obj->Package.Elements[LPI_IDX_LEVELID].Type != ACPI_TYPE_INTEGER) {
		fwts_log_error(fw,
			"AML_050: %s._LPI LevelID is not an Integer (type %u).",
			path, obj->Package.Elements[LPI_IDX_LEVELID].Type);
		goto FAILED;
	}

	rev = obj->Package.Elements[LPI_IDX_REVISION].Integer.Value;
	count = obj->Package.Elements[LPI_IDX_COUNT].Integer.Value;
	levelid = obj->Package.Elements[LPI_IDX_LEVELID].Integer.Value;

	if (rev != 0) {
		fwts_log_error(fw,
			"AML_050: %s._LPI revision %" PRIu64
			" is not 0 (BRS requires revision 0).",
			path, rev);
		goto FAILED;
	}

	if (count != obj->Package.Count - LPI_STATE_FIRST) {
		fwts_log_error(fw,
			"AML_050: %s._LPI Count (%" PRIu64
			") does not match the number of state packages (%u).",
			path, count,
			obj->Package.Count - LPI_STATE_FIRST);
		goto FAILED;
	}

	fwts_log_info(fw,
		"AML_050: %s._LPI revision=%" PRIu64 " LevelID=0x%" PRIx64
		" Count=%" PRIu64 " (package count %u).",
		path, rev, levelid, count, obj->Package.Count);

	for (i = LPI_STATE_FIRST; i < obj->Package.Count; i++) {
		bool enabled = false;

		if (!method_brsi_aml050_lpi_state_ok(fw, path,
				i - LPI_STATE_FIRST + 1,
				&obj->Package.Elements[i], &enabled))
			goto FAILED;
		if (enabled)
			saw_enabled = true;
	}
	free(buf.Pointer);
	if (!saw_enabled) {
		fwts_log_info(fw,
			"AML_050: %s._LPI has no enabled states.",
			path);
		return AE_OK;
	}
	*usable = true;
	return AE_OK;
FAILED:
	ctx->failed++;
	free(buf.Pointer);
	return AE_OK;
}

static ACPI_STATUS method_brsi_aml050_walk_helper(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value,
	bool is_processor)
{
	method_brsi_aml050_ctx *ctx = context;
	fwts_framework *fw = ctx->fw;
	ACPI_STATUS status;
	char device_path[128];
	ACPI_HANDLE parent = NULL;
	ACPI_HANDLE lpi_handle = NULL;
	ACPI_HANDLE cst_handle = NULL;
	ACPI_HANDLE csd_handle = NULL;
	bool usable = false;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	if (is_processor)
		ctx->harts++;

	method_brsi_acpi_fullname(handle, device_path, sizeof(device_path));

	status = method_brsi_aml050_lpi_eval(ctx, handle, device_path, &usable);
	if (status == AE_NOT_FOUND) {
		if (is_processor &&
		    ((ACPI_SUCCESS(AcpiGetHandle(handle, "_CST", &cst_handle)) &&
		      cst_handle) ||
		    (ACPI_SUCCESS(AcpiGetHandle(handle, "_CSD", &csd_handle)) &&
		      csd_handle))) {
			ctx->legacy++;
			fwts_log_error(fw,
				"AML_050: %s has no _LPI but has _CST or _CSD.",
				device_path);
		}

		if (ACPI_SUCCESS(AcpiGetParent(handle, &parent)) && parent &&
		    (fwts_acpi_object_has_id(parent, HID_CONTAINER) == FWTS_TRUE) &&
		    ACPI_SUCCESS(AcpiGetHandle(parent, "_LPI",
				 &lpi_handle)) && lpi_handle) {
			ctx->absent++;
			fwts_log_error(fw,
				"AML_050: %s has no _LPI, but its parent "
				"processor container does.",
				device_path);
		}
		return AE_OK;
	}
	if (ACPI_FAILURE(status) || !usable)
		return status;

	if (is_processor)
		ctx->processors++;
	else
		ctx->containers++;
	return AE_OK;
}

static ACPI_STATUS method_brsi_aml050_walk_device(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	if (fwts_acpi_object_has_id(handle, HID_CPU) == FWTS_TRUE)
		return method_brsi_aml050_walk_helper(handle, nesting_level,
			context, return_value, true);

	if (fwts_acpi_object_has_id(handle, HID_CONTAINER) == FWTS_TRUE)
		return method_brsi_aml050_walk_helper(handle, nesting_level,
			context, return_value, false);

	return AE_OK;
}

static ACPI_STATUS method_brsi_aml050_walk_processor(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	return method_brsi_aml050_walk_helper(handle, nesting_level, context, return_value, true);
}

static int method_brsi_aml050(fwts_framework *fw)
{
	method_brsi_aml050_ctx ctx;
	fwts_bool lpi;
	uint32_t granted = 0;
	ACPI_STATUS status;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	lpi = method_brsi_negotiate_osc(fw, OSC_SB_PCLPI_SUPPORT, &granted, "AML_050", "LPI");

	status = AcpiWalkNamespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT,
		ACPI_UINT32_MAX, method_brsi_aml050_walk_device, NULL, &ctx, NULL);
	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND)
		status = AcpiWalkNamespace(ACPI_TYPE_PROCESSOR, ACPI_ROOT_OBJECT,
			ACPI_UINT32_MAX, method_brsi_aml050_walk_processor,
			NULL, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_050: could not enumerate processor containers, "
			HID_CPU " or Processor() objects (%s). "
			"The _LPI check was not completed.",
			AcpiFormatException(status));
		return FWTS_OK;
	}

	if (lpi != FWTS_BOOL_ERROR && ((granted & OSC_SB_PCLPI_SUPPORT) == 0) &&
	    (ctx.processors > 0 || ctx.containers > 0) && !ctx.failed) {
		fwts_warning(fw,
			"AML_050: LPI objects are present but \\_SB._OSC "
			"did not acknowledge the corresponding capability "
			"bit (0x%x). Linux may ignore them.",
			OSC_SB_PCLPI_SUPPORT);
		fwts_advice(fw,
			"Set the LPI bit in the capabilities returned by "
			"\\_SB._OSC if the platform intends the OS to use it.");
	}

	if (ctx.harts == 0) {
		fwts_warning(fw,
			"AML_050: no per-hart " HID_CPU " or Processor() "
			"objects found. This should not happen on a valid "
			"RISC-V ACPI system.");
	}

	if (ctx.failed) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_050_LPI",
			"%u _LPI package(s) are malformed or invalid.",
			ctx.failed);
	}

	if (ctx.absent) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_050_PARENT",
			"%u processor or processor container object(s) have no "
			"_LPI, but their parent processor container does.",
			ctx.absent);
	}

	if (ctx.legacy) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_050_CSTATE",
			"%u processor object(s) have no _LPI but have "
			"_CST or _CSD.",
			ctx.legacy);
	}

	if (ctx.failed || ctx.absent || ctx.legacy)
		return FWTS_OK;

	if (ctx.processors == 0 && ctx.containers == 0) {
		if (no_os_idle_states) {
			fwts_skipped(fw,
				"AML_050: --brs-i-no-os-idle-states specified; "
				"platform does not describe OS-directed "
				"hart idle states.");
		} else {
			fwts_warning(fw,
				"AML_050: no _LPI and no legacy C-states found. "
				"If the platform does not support OS-directed "
				"idle states, re-run with "
				"--brs-i-no-os-idle-states.");
		}
	} else {
		fwts_passed(fw,
			"AML_050: %u processor object(s) and %u processor "
			"container(s) describe idle states via _LPI.",
			ctx.processors, ctx.containers);
	}

	return FWTS_OK;
}

typedef struct {
	fwts_framework *fw;
	unsigned int found;
	unsigned int failed;
	unsigned int request_failed;
} method_brsi_aml060_ctx;

static ACPI_STATUS method_brsi_aml060_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml060_ctx *ctx = context;
	fwts_acpi_time_buffer real_time;
	ACPI_OBJECT *grt_result = NULL;
	fwts_acpi_time_buffer *got;
	char device_path[128];
	ACPI_STATUS status;
	ACPI_OBJECT arg0;
	uint64_t gcp = 0;
	uint64_t srt = 0;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	ctx->found++;

	method_brsi_acpi_fullname(handle, device_path, sizeof(device_path));

	fwts_log_info(ctx->fw, "AML_060: found TAD %s (HID %s).",
		device_path, HID_TAD);

	status = method_brsi_eval(handle, "_GCP", NULL, 0, &gcp, NULL);
	if (status == AE_NOT_FOUND || status == AE_TYPE) {
		if (status == AE_NOT_FOUND)
			fwts_log_error(ctx->fw,
				"AML_060: %s._GCP is mandatory but missing.",
				device_path);
		else
			fwts_log_error(ctx->fw,
				"AML_060: %s._GCP did not return an Integer.",
				device_path);
		goto FAILED;
	}
	if (ACPI_FAILURE(status)) {
		fwts_log_warning(ctx->fw,
			"AML_060: %s._GCP failed to evaluate (%s).",
			device_path, AcpiFormatException(status));
		return status;
	}

	fwts_log_info(ctx->fw, "AML_060: %s._GCP returned 0x%" PRIx64 ".",
		device_path, gcp);
	if (gcp & ~0x1ff) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._GCP reserved bits 9..31 are set.",
			device_path);
		goto FAILED;
	} else if (!(gcp & 0x4)) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._GCP bit 2 (get/set real time) is not set.",
			device_path);
		goto FAILED;
	}

	status = method_brsi_eval(handle, "_GRT", NULL, 0, NULL, &grt_result);
	if (status == AE_NOT_FOUND || status == AE_TYPE) {
		if (status == AE_NOT_FOUND)
			fwts_log_error(ctx->fw,
				"AML_060: %s._GRT is mandatory but missing.",
				device_path);
		else
			fwts_log_error(ctx->fw,
				"AML_060: %s._GRT did not return a Buffer.",
				device_path);
		goto FAILED;
	}
	if (ACPI_FAILURE(status)) {
		fwts_log_warning(ctx->fw,
			"AML_060: %s._GRT failed to evaluate (%s).",
			device_path, AcpiFormatException(status));
		return status;
	}

	if (grt_result == NULL || grt_result->Type != ACPI_TYPE_BUFFER) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._GRT returned type %u, expected a Buffer.",
			device_path,
			grt_result ? grt_result->Type : 0);
		goto FAILED;
	}

	if (grt_result->Buffer.Pointer == NULL ||
	    grt_result->Buffer.Length != sizeof(fwts_acpi_time_buffer)) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._GRT returned a Buffer of %u bytes, "
			"expected %zu.",
			device_path, grt_result->Buffer.Length,
			sizeof(fwts_acpi_time_buffer));
		goto FAILED;
	}

	got = (fwts_acpi_time_buffer *)grt_result->Buffer.Pointer;
	if (got->valid == 0) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._GRT Valid is 0. ACPI 6.6 section "
			"9.17.3 defines this as a failed request.",
			device_path);
		free(grt_result);
		ctx->request_failed++;
		return AE_OK;
	}
	if (got->valid != 1) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._GRT Valid is %u, expected 1.",
			device_path, got->valid);
		goto FAILED;
	}

	fwts_log_info(ctx->fw,
		"AML_060: %s._GRT returned a %u-byte time buffer with Valid=1.",
		device_path, grt_result->Buffer.Length);
	free(grt_result);
	grt_result = NULL;

	memset(&real_time, 0, sizeof(real_time));
	real_time.year = 2000;
	real_time.month = 1;
	real_time.day = 1;
	real_time.hour = 0;
	real_time.minute = 0;
	real_time.milliseconds = 1;
	real_time.timezone = 0;

	arg0.Type = ACPI_TYPE_BUFFER;
	arg0.Buffer.Length = sizeof(real_time);
	arg0.Buffer.Pointer = (void *)&real_time;

	status = method_brsi_eval(handle, "_SRT", &arg0, 1, &srt, NULL);
	if (status == AE_NOT_FOUND || status == AE_TYPE) {
		if (status == AE_NOT_FOUND)
			fwts_log_error(ctx->fw,
				"AML_060: %s._SRT is mandatory but missing.",
				device_path);
		else
			fwts_log_error(ctx->fw,
				"AML_060: %s._SRT did not return an Integer.",
				device_path);
		goto FAILED;
	}
	if (ACPI_FAILURE(status)) {
		fwts_log_warning(ctx->fw,
			"AML_060: %s._SRT failed to evaluate (%s).",
			device_path, AcpiFormatException(status));
		return status;
	}

	fwts_log_info(ctx->fw, "AML_060: %s._SRT returned 0x%" PRIx64 ".",
		device_path, srt);
	if (srt != 0) {
		fwts_log_error(ctx->fw,
			"AML_060: %s._SRT returned non-zero (0x%" PRIx64
			"), expected 0 (success).",
			device_path, srt);
		goto FAILED;
	}

	return AE_OK;

FAILED:
	if (grt_result)
		free(grt_result);
	ctx->failed++;

	return AE_OK;
}

static int method_brsi_aml060(fwts_framework *fw)
{
	bool online = !(fw->acpi_table_acpidump_file || fw->acpi_table_path);
	bool efi_probed = false;
	uint32_t runtimeservicessupported;
	uint32_t runtimeservicesexpect;
	method_brsi_aml060_ctx ctx;
	ACPI_STATUS status;
	int fd = -1;

	if (online && fwts_lib_efi_runtime_module_init(fw, &fd) == FWTS_OK) {
		fwts_uefi_rt_support_status_get(fd, &runtimeservicessupported);
		fwts_lib_efi_runtime_close(fd);
		fwts_lib_efi_runtime_unload_module(fw);
		efi_probed = true;

		runtimeservicesexpect = EFI_RT_SUPPORTED_GET_TIME | EFI_RT_SUPPORTED_SET_TIME;
		if ((runtimeservicessupported & runtimeservicesexpect) == runtimeservicesexpect) {
			fwts_skipped(fw,
				"AML_060: UEFI Runtime Services GetTime and "
				"SetTime are supported. The RTC is not on an "
				"OS-managed bus, so Time and Alarm Device is "
				"not required.");
			return FWTS_OK;
		}
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	status = AcpiGetDevices(HID_TAD, method_brsi_aml060_walk, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_060: could not enumerate Time and Alarm Device "
			"(HID %s) objects (%s). The TAD check was not completed.",
			HID_TAD, AcpiFormatException(status));
		return FWTS_OK;
	}

	if (ctx.failed)
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_060_METHOD",
			"%u of %u Time and Alarm Device(s) have a malformed "
			"_GCP, _GRT, or _SRT.",
			ctx.failed, ctx.found);

	if (ctx.request_failed)
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_060_VALID",
			"%u of %u Time and Alarm Device(s) returned _GRT with "
			"Valid=0 (ACPI 6.6 section 9.17.3: request failed).",
			ctx.request_failed, ctx.found);

	if (ctx.failed || ctx.request_failed)
		return FWTS_OK;

	if (ctx.found == 0) {
		if (no_osbus_rtc)
			fwts_skipped(fw,
				"AML_060: --brs-i-no-osbus-rtc specified; no RTC "
				"on an OS-managed bus, Time and Alarm Device is "
				"not required.");
		else if (online && !efi_probed)
			fwts_warning(fw,
				"AML_060: the EFI test interface could not be opened. "
				"The location of the RTC bus is unknown, so AML_060 "
				"cannot decide whether a Time and Alarm Device is "
				"required. Re-run with --brs-i-no-osbus-rtc if this "
				"system has no RTC on an OS-managed bus.");
		else
			fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_060_NO_TAD",
				"No Time and Alarm Device (HID %s) found. "
				"Systems with an RTC on an OS-managed bus MUST "
				"implement a TAD with functioning _GCP (bit 2), "
				"_GRT and _SRT. Re-run with --brs-i-no-osbus-rtc "
				"if this system has no such RTC.",
				HID_TAD);
	} else {
		fwts_passed(fw,
			"AML_060: %u Time and Alarm Device(s) return the "
			"ACPI-defined values: _GCP with bit 2 set, a _GRT "
			"buffer with Valid=1, and _SRT returning 0.",
			ctx.found);
	}

	return FWTS_OK;
}

typedef struct {
	fwts_framework *fw;
	char name[128];
	bool has_gsbus;
	bool has_reg;
	bool in_parent;
	unsigned int regions;
} method_brsi_aml070_region;

typedef struct {
	fwts_framework *fw;
	unsigned int found;
	fwts_list list;
} method_brsi_aml070_ctx;

static ACPI_STATUS method_brsi_aml070_region_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml070_region *info = context;
	ACPI_NAMESPACE_NODE *node;
	ACPI_OPERAND_OBJECT *obj;
	UINT8 space_id;
	const char *space;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	node = ACPI_CAST_PTR(ACPI_NAMESPACE_NODE, handle);
	if (node == NULL || node->Object == NULL)
		return AE_OK;

	obj = node->Object;
	space_id = obj->Region.SpaceId;
	space = AcpiUtGetRegionName(space_id);
	info->regions++;
	if (space_id == ACPI_ADR_SPACE_GSBUS)
		info->has_gsbus = true;

	if (info->in_parent)
		fwts_log_info(info->fw,
			"AML_070: a %s OperationRegion is directly under the parent of %s.",
			space, info->name);
	else
		fwts_log_info(info->fw,
			"AML_070: %s has a %s OperationRegion.",
			info->name, space);

	return AE_OK;
}

static ACPI_STATUS method_brsi_aml070_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml070_ctx *ctx = context;
	method_brsi_aml070_region *info;
	ACPI_HANDLE parent = NULL;
	ACPI_HANDLE reg_handle = NULL;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	ctx->found++;

	info = calloc(1, sizeof(*info));
	if (info == NULL || fwts_list_append(&ctx->list, info) == NULL) {
		if (info)
			free(info);
		return AE_NO_MEMORY;
	}

	method_brsi_acpi_fullname(handle, info->name, sizeof(info->name));

	fwts_log_info(ctx->fw, "AML_070: found TAD %s (HID %s).",
		info->name, HID_TAD);

	info->fw = ctx->fw;
	if (ACPI_SUCCESS(AcpiGetParent(handle, &parent)) && parent) {
		if (ACPI_SUCCESS(AcpiGetHandle(parent, "_REG", &reg_handle)) && reg_handle) {
			info->has_reg = true;
			fwts_log_info(ctx->fw,
				"AML_070: the parent of %s has _REG.", info->name);
		}
	}

	info->in_parent = false;
	status = AcpiWalkNamespace(ACPI_TYPE_REGION, handle, ACPI_UINT32_MAX,
		method_brsi_aml070_region_walk, NULL, info, NULL);
	if ((ACPI_SUCCESS(status) || status == AE_NOT_FOUND) && parent) {
		info->in_parent = true;
		status = AcpiWalkNamespace(ACPI_TYPE_REGION, parent, 1,
			method_brsi_aml070_region_walk, NULL, info, NULL);
	}
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_log_warning(ctx->fw,
			"AML_070: could not walk OperationRegions for %s (%s).",
			info->name, AcpiFormatException(status));
		return status;
	}

	if (info->regions == 0) {
		fwts_log_info(ctx->fw,
			"AML_070: %s has no OperationRegion, and none is "
			"directly under its parent.",
			info->name);
	}

	return AE_OK;
}

static int method_brsi_aml070(fwts_framework *fw)
{
	method_brsi_aml070_ctx ctx;
	fwts_list_link *item;
	ACPI_STATUS status;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;
	fwts_list_init(&ctx.list);

	status = AcpiGetDevices(HID_TAD, method_brsi_aml070_walk, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_070: could not enumerate Time and Alarm Device "
			"(HID %s) objects (%s). The driver-dependency check "
			"was not completed.",
			HID_TAD, AcpiFormatException(status));
		fwts_list_free_items(&ctx.list, free);
		return FWTS_OK;
	}

	if (ctx.found == 0) {
		fwts_skipped(fw,
			"AML_070: no Time and Alarm Device (HID %s) found; "
			"requirement applies only when a TAD is implemented.",
			HID_TAD);
		goto done;
	}

	fwts_list_foreach(item, &ctx.list) {
		method_brsi_aml070_region *info =
			fwts_list_data(method_brsi_aml070_region *, item);

		if (info->regions == 0) {
			fwts_warning(fw,
				"AML_070: checking %s found no OperationRegion on the "
				"device and none directly under its parent. Compliance "
				"with the vendor-driver requirement is not confirmed.",
				info->name);
		} else if (info->has_gsbus || info->has_reg) {
			fwts_warning(fw,
				"AML_070: checking %s found %s%s%s. These observations "
				"do not show that _GCP, _GRT, or _SRT depends on a "
				"system-specific OS driver.",
				info->name,
				info->has_gsbus ? "a GenericSerialBus OperationRegion" : "",
				(info->has_gsbus && info->has_reg) ? " and " : "",
				info->has_reg ? "a _REG method on the parent" : "");
		} else {
			fwts_warning(fw,
				"AML_070: checking %s found an OperationRegion other "
				"than GenericSerialBus, and no _REG on the parent. "
				"Compliance with the vendor-driver requirement is "
				"not confirmed.",
				info->name);
		}
	}

	fwts_advice(fw,
		"AML_070 requires TADs to function without vendor-specific "
		"OS drivers. This check inspects OperationRegions on the TAD, "
		"OperationRegions directly under its parent, and _REG on the "
		"parent. It cannot prove which regions _GRT, _SRT, or _GCP use.");

done:
	fwts_list_free_items(&ctx.list, free);
	return FWTS_OK;
}

typedef struct {
	fwts_framework *fw;
	const char *hid;
	const char *kind;
	unsigned int found;
	unsigned int failed;
} method_brsi_aml080_ctx;

static ACPI_STATUS method_brsi_aml080_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml080_ctx *ctx = context;
	char device_path[128];
	uint64_t gsb = 0;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	ctx->found++;

	method_brsi_acpi_fullname(handle, device_path, sizeof(device_path));

	fwts_log_info(ctx->fw, "AML_080: found %s %s (HID %s).",
		ctx->kind, device_path, ctx->hid);

	status = method_brsi_eval(handle, "_GSB", NULL, 0, &gsb, NULL);

	if (status == AE_NOT_FOUND || status == AE_TYPE) {
		if (status == AE_NOT_FOUND)
			fwts_log_error(ctx->fw,
				"AML_080: %s._GSB is mandatory but missing.", device_path);
		else
			fwts_log_error(ctx->fw,
				"AML_080: %s._GSB did not return an Integer.", device_path);
		ctx->failed++;
	} else if(ACPI_FAILURE(status)) {
		fwts_log_error(ctx->fw,
			"AML_080: %s._GSB failed to evaluate(%s)",
			device_path, AcpiFormatException(status));
		return status;
	}else {
		fwts_log_info(ctx->fw,
			"AML_080: %s._GSB returned GSI base 0x%" PRIx64 ".",
			device_path, gsb);
	}

	return AE_OK;
}

static int method_brsi_aml080(fwts_framework *fw)
{
	method_brsi_aml080_ctx ctx;
	ACPI_STATUS status;

	/*
	 * AML_080: every PLIC (RSCV0001) and APLIC (RSCV0002) namespace
	 * device must implement _GSB returning the GSI base as an Integer.
	 * Device presence when MADT has matching entries is AML_100.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	ctx.hid = HID_PLIC;
	ctx.kind = "PLIC";
	status = AcpiGetDevices(HID_PLIC, method_brsi_aml080_walk, &ctx, NULL);

	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND) {
		ctx.hid = HID_APLIC;
		ctx.kind = "APLIC";
		status = AcpiGetDevices(HID_APLIC, method_brsi_aml080_walk, &ctx, NULL);
	}

	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_080: could not enumerate %s (HID %s) devices (%s). "
			"The _GSB check was not completed.",
			ctx.kind, ctx.hid, AcpiFormatException(status));
		return FWTS_OK;
	}

	if (ctx.found == 0) {
		fwts_skipped(fw,
			"AML_080: no PLIC (HID %s) or APLIC (HID %s) device "
			"found; _GSB is required on those objects when they "
			"exist.",
			HID_PLIC, HID_APLIC);
		return FWTS_OK;
	}

	if (ctx.failed)
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_080",
			"%u of %u PLIC/APLIC device(s) failed _GSB.",
			ctx.failed, ctx.found);
	else
		fwts_passed(fw,
			"AML_080: %u PLIC/APLIC device(s) implement _GSB "
			"returning an Integer GSI base.",
			ctx.found);

	return FWTS_OK;
}

/* Device Properties UUID: daffd814-6eba-4d8c-8a91-bc9bbf4aa301 */
static const uint8_t dsd_devprop_uuid[16] = {
	0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d,
	0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01
};

typedef struct {
	fwts_framework *fw;
	unsigned int found;
	unsigned int failed;
	unsigned int clock_messing;
	unsigned int clock_zero;
} method_brsi_aml090_ctx;

static bool method_brsi_aml090_dsd_uuid_match(const ACPI_OBJECT *obj)
{
	if (obj == NULL || obj->Type != ACPI_TYPE_BUFFER)
		return false;
	if (obj->Buffer.Length != sizeof(dsd_devprop_uuid))
		return false;
	return memcmp(obj->Buffer.Pointer, dsd_devprop_uuid,
		sizeof(dsd_devprop_uuid)) == 0;
}

static void method_brsi_aml090_dsd_check(
	fwts_framework *fw,
	char *device_path,
	ACPI_OBJECT *obj,
	method_brsi_aml090_ctx *ctx)
{
	uint32_t i, j;
	bool found_clk = false;
	bool clock_zero = false;
	int match_cnt = 0;

	if (obj == NULL) {
		ctx->failed++;
		fwts_log_error(fw, "AML_090: %s._DSD did not return a Package.", device_path);
		return;
	}

	if (obj->Package.Count & 1) {
		ctx->failed++;
		fwts_log_error(fw,
			"AML_090: %s._DSD must contain UUID/data pairs "
			"(even element count), got %" PRIu32 ".",
			device_path, obj->Package.Count);
		return;
	}

	for (i = 0; i < obj->Package.Count; i += 2) {
		ACPI_OBJECT *uuid = &obj->Package.Elements[i];
		ACPI_OBJECT *data = &obj->Package.Elements[i + 1];

		if (!method_brsi_aml090_dsd_uuid_match(uuid))
			continue;

		match_cnt++;
		if (match_cnt > 1) {
			ctx->failed++;
			fwts_log_error(fw,
				"AML_090: %s._DSD contains more than one Device "
				"Properties UUID "
				"(daffd814-6eba-4d8c-8a91-bc9bbf4aa301).",
				device_path);
			return;
		}

		if (data->Type != ACPI_TYPE_PACKAGE) {
			ctx->failed++;
			fwts_log_error(fw,
				"AML_090: %s._DSD Device Properties data is not "
				"a Package.",
				device_path);
			return;
		}

		for (j = 0; j < data->Package.Count; j++) {
			ACPI_OBJECT *prop = &data->Package.Elements[j];
			ACPI_OBJECT *key, *val;
			const char *keystr;
			uint64_t valint;

			if (prop->Type != ACPI_TYPE_PACKAGE ||
			    prop->Package.Count != 2) {
				ctx->failed++;
				fwts_log_error(fw,
					"AML_090: %s._DSD property %" PRIu32
					" is not a 2-element Package.",
					device_path, j);
				return;
			}

			key = &prop->Package.Elements[0];
			val = &prop->Package.Elements[1];

			if (key == NULL ||
			    key->Type != ACPI_TYPE_STRING || key->String.Pointer == NULL) {
				ctx->failed++;
				fwts_log_error(fw,
					"AML_090: %s._DSD property %" PRIu32
					" key is not a String.",
					device_path, j);
				return;
			}
			keystr = key->String.Pointer;

			if (strcmp(keystr, "clock-frequency") != 0 &&
			    strcmp(keystr, "reg-offset") != 0 &&
			    strcmp(keystr, "reg-shift") != 0 &&
			    strcmp(keystr, "reg-io-width") != 0 &&
			    strcmp(keystr, "fifo-size") != 0)
				continue;

			if (val == NULL || val->Type != ACPI_TYPE_INTEGER) {
				ctx->failed++;
				fwts_log_error(fw,
					"AML_090: %s._DSD property \"%s\" is not "
					"an Integer.",
					device_path, keystr);
				return;
			}
			valint = val->Integer.Value;

			fwts_log_info(fw,
				"AML_090: %s._DSD \"%s\" = %" PRIu64 ".",
				device_path, keystr, valint);

			if (strcmp(keystr, "clock-frequency") == 0) {
				found_clk = true;
				if (valint == 0) {
					clock_zero = true;
					fwts_log_warning(fw,
						"AML_090: %s._DSD clock-frequency "
						"is 0; baud rate cannot be set.",
						device_path);
				}
			}

			if (strcmp(keystr, "reg-io-width") == 0) {
				if (valint != 1 && valint != 2 &&
						valint != 4 && valint != 8) {
					ctx->failed++;
					fwts_log_error(fw,
						"AML_090: %s._DSD reg-io-width "
						"must be 1, 2, 4 or 8.",
						device_path);
					return;
				}
			}
		}
	}

	if (match_cnt > 0) {
		if (!found_clk)
			ctx->clock_messing++;
		if (clock_zero)
			ctx->clock_zero++;
		return;
	}

	ctx->failed++;
	fwts_log_error(fw,
		"AML_090: %s._DSD has no Device Properties UUID "
		"(daffd814-6eba-4d8c-8a91-bc9bbf4aa301).",
		device_path);
}

static ACPI_STATUS method_brsi_uart_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	method_brsi_aml090_ctx *ctx = context;
	char device_path[128];
	ACPI_OBJECT *dsd_obj = NULL;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	ctx->found++;

	method_brsi_acpi_fullname(handle, device_path, sizeof(device_path));

	fwts_log_info(ctx->fw, "AML_090: found UART %s (HID %s).",
		device_path, HID_UART);

	status = method_brsi_eval(handle, "_DSD", NULL, 0, NULL, &dsd_obj);
	if (status == AE_NOT_FOUND || status == AE_TYPE) {
		if (status == AE_NOT_FOUND)
			fwts_log_error(ctx->fw,
				"AML_090: %s._DSD is mandatory but missing.",
				device_path);
		else
			fwts_log_error(ctx->fw,
				"AML_090: %s._DSD did not return a Package.",
				device_path);
		ctx->failed++;
	} else if (ACPI_FAILURE(status)) {
		fwts_log_warning(ctx->fw,
			"AML_090: %s._DSD failed to evaluate (%s).",
			device_path, AcpiFormatException(status));
		return status;
	} else {
		method_brsi_aml090_dsd_check(ctx->fw, device_path, dsd_obj, ctx);
		free(dsd_obj);
	}

	return AE_OK;
}

static int method_brsi_aml090(fwts_framework *fw)
{
	method_brsi_aml090_ctx ctx;
	ACPI_STATUS status;

	/*
	 * AML_090: RSCV0003 UART devices must implement the UART device
	 * properties (BRS acpi-prop.adoc) via _DSD Device Properties UUID.
	 * clock-frequency may be zero; that precludes setting the baud rate.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	status = AcpiGetDevices(HID_UART, method_brsi_uart_walk, &ctx, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_090: could not enumerate UART (HID %s) devices (%s). "
			"The _DSD check was not completed.",
			HID_UART, AcpiFormatException(status));
		return FWTS_OK;
	}

	if (ctx.found == 0) {
		fwts_skipped(fw,
			"AML_090: no UART device (HID %s) found; UART "
			"properties are required on those objects when they "
			"exist.",
			HID_UART);
		return FWTS_OK;
	}

	if (ctx.failed)
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_090_DSD",
			"%u of %u UART device(s) (HID %s) have a malformed "
			"_DSD Device Properties package (missing, wrong type, "
			"duplicate UUID, or invalid reg-io-width).",
			ctx.failed, ctx.found, HID_UART);

	if (ctx.clock_messing)
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_090_CLOCK",
			"%u of %u UART device(s) (HID %s) have no "
			"clock-frequency property.",
			ctx.clock_messing, ctx.found, HID_UART);

	if (ctx.clock_zero)
		fwts_warning(fw,
			"AML_090: %u of %u UART device(s) (HID %s) have "
			"clock-frequency of 0; baud rate cannot be set.",
			ctx.clock_zero, ctx.found, HID_UART);

	if (ctx.failed || ctx.clock_messing || ctx.clock_zero)
		return FWTS_OK;

	fwts_passed(fw,
		"AML_090: %u UART device(s) (HID %s) implement "
		"UART device properties in _DSD.",
		ctx.found, HID_UART);

	return FWTS_OK;
}

typedef enum {
	METHOD_BRSI_INTC_PLIC,
	METHOD_BRSI_INTC_APLIC,
	METHOD_BRSI_INTC_MAX,
} method_brsi_aml100_intc_type;

typedef struct {
	method_brsi_aml100_intc_type	type;
	uint32_t			gsi_base;
	bool				matched;
} method_brsi_aml100_intc;

typedef struct {
	fwts_framework		*fw;
	fwts_list		intc_list;
	method_brsi_aml100_intc_type	type;
} method_brsi_aml100_ctx;

static char *method_brsi_aml100_intc_kind(method_brsi_aml100_intc_type type)
{
	char* kinds[] = {"PLIC", "APLIC"};
	return type < METHOD_BRSI_INTC_MAX ? kinds[type] : "(unknown)";
}

static char *method_brsi_aml100_intc_hid(method_brsi_aml100_intc_type type)
{
	char* hids[] = {HID_PLIC, HID_APLIC};
	return type < METHOD_BRSI_INTC_MAX ? hids[type] : "(unknown)";
}

static int method_brsi_aml100_intc_add(
	fwts_list *list,
	method_brsi_aml100_intc_type type,
	uint32_t gsi_base)
{
	method_brsi_aml100_intc *ic;

	ic = calloc(1, sizeof(*ic));
	if (ic == NULL || fwts_list_append(list, ic) == NULL) {
		if (ic)
			free(ic);
		return FWTS_OUT_OF_MEMORY;
	}

	ic->type = type;
	ic->gsi_base = gsi_base;

	return FWTS_OK;
}

static int method_brsi_aml100_collect_intc(
	fwts_framework *fw,
	method_brsi_aml100_ctx *ctx)
{
	ssize_t length;
	uint8_t *data;

	fwts_list_init(&ctx->intc_list);

	data = mtable->data;
	length = mtable->length;
	if (length < (ssize_t)sizeof(fwts_acpi_table_madt)) {
		fwts_warning(fw,
			"AML_100: MADT is truncated (%zd bytes). "
			"The correlation check was not completed.",
			length);
		return FWTS_ERROR;
	}

	data += sizeof(fwts_acpi_table_madt);
	length -= sizeof(fwts_acpi_table_madt);

	while (length > (ssize_t)sizeof(fwts_acpi_madt_sub_table_header)) {
		fwts_acpi_madt_sub_table_header *hdr =
			(fwts_acpi_madt_sub_table_header *)data;
		ssize_t body;

		if (hdr->length < sizeof(*hdr) || hdr->length > length) {
			fwts_warning(fw,
				"AML_100: MADT subtable length %" PRIu8
				" is invalid with %zd bytes remaining. "
				"The correlation check was not completed.",
				hdr->length, length);
			return FWTS_ERROR;
		}

		data += sizeof(*hdr);
		length -= sizeof(*hdr);
		body = hdr->length - sizeof(*hdr);

		if (hdr->type == FWTS_MADT_PLIC) {
			if (body < (ssize_t)sizeof(fwts_acpi_madt_plic)) {
				fwts_warning(fw,
					"AML_100: MADT PLIC entry is truncated "
					"(%zd bytes, need %zu). "
					"The correlation check was not completed.",
					body, sizeof(fwts_acpi_madt_plic));
				return FWTS_ERROR;
			}
			fwts_acpi_madt_plic *plic = (fwts_acpi_madt_plic *)data;

			if (method_brsi_aml100_intc_add(&ctx->intc_list,
				METHOD_BRSI_INTC_PLIC, plic->gsi_base) != FWTS_OK) {
				fwts_warning(fw,
					"AML_100: could not record MADT PLIC "
					"gsi_base=0x%" PRIx32 ". "
					"The correlation check was not completed.",
					plic->gsi_base);
				return FWTS_ERROR;
			}
			fwts_log_info(fw,
				"AML_100: MADT PLIC id=%u gsi_base=0x%" PRIx32 ".",
				plic->id, plic->gsi_base);
		}
		if (hdr->type == FWTS_MADT_APLIC) {
			if (body < (ssize_t)sizeof(fwts_acpi_madt_aplic)) {
				fwts_warning(fw,
					"AML_100: MADT APLIC entry is truncated "
					"(%zd bytes, need %zu). "
					"The correlation check was not completed.",
					body, sizeof(fwts_acpi_madt_aplic));
				return FWTS_ERROR;
			}
			fwts_acpi_madt_aplic *aplic = (fwts_acpi_madt_aplic *)data;

			if (method_brsi_aml100_intc_add(&ctx->intc_list,
				METHOD_BRSI_INTC_APLIC, aplic->gsi_base) != FWTS_OK) {
				fwts_warning(fw,
					"AML_100: could not record MADT APLIC "
					"gsi_base=0x%" PRIx32 ". "
					"The correlation check was not completed.",
					aplic->gsi_base);
				return FWTS_ERROR;
			}
			fwts_log_info(fw,
				"AML_100: MADT APLIC id=%u gsi_base=0x%" PRIx32 ".",
				aplic->id, aplic->gsi_base);
		}

		data += body;
		length -= body;
	}

	if (length) {
		fwts_warning(fw,
			"AML_100: MADT has %zd trailing bytes. "
			"The correlation check was not completed.",
			length);
		return FWTS_ERROR;
	}

	return FWTS_OK;
}

static ACPI_STATUS method_brsi_aml100_walk(
	ACPI_HANDLE handle,
	UINT32 nesting_level,
	void *context,
	void **return_value)
{
	const char *kind;
	const char *hid;

	method_brsi_aml100_ctx *ctx = context;
	method_brsi_aml100_intc *hit = NULL;
	fwts_list_link *item;
	char device_path[128];
	uint64_t gsb = 0;
	ACPI_STATUS status;

	FWTS_UNUSED(nesting_level);
	FWTS_UNUSED(return_value);

	kind = method_brsi_aml100_intc_kind(ctx->type);
	hid = method_brsi_aml100_intc_hid(ctx->type);

	method_brsi_acpi_fullname(handle, device_path, sizeof(device_path));

	fwts_log_info(ctx->fw, "AML_100: found %s %s (HID %s).",
		kind, device_path, hid);

	status = method_brsi_eval(handle, "_GSB", NULL, 0, &gsb ,NULL);
	if (status == AE_NOT_FOUND) {
		fwts_log_info(ctx->fw,
			"AML_100: %s has no _GSB. AML_080 reports a missing "
			"_GSB; this device is not used to match a MADT entry.",
			device_path);
		return AE_OK;
	}
	if (ACPI_FAILURE(status)) {
		fwts_log_warning(ctx->fw,
			"AML_100: %s._GSB failed to evaluate (%s).",
			device_path, AcpiFormatException(status));
		return status;
	}

	fwts_log_info(ctx->fw, "AML_100: %s._GSB = 0x%" PRIx64 ".",
		device_path, gsb);

	fwts_list_foreach(item, &ctx->intc_list) {
		method_brsi_aml100_intc *ic =
			fwts_list_data(method_brsi_aml100_intc *, item);

		if (ic->type != ctx->type)
			continue;

		if (ic->gsi_base != gsb)
			continue;

		hit = ic;
		break;
	}

	if (hit == NULL) {
		fwts_log_info(ctx->fw,
			"AML_100: %s has no MADT %s entry with GSI base "
			"0x%" PRIx64 ".",
			device_path, kind, gsb);
		return AE_OK;
	}

	if (hit->matched)
		fwts_log_warning(ctx->fw,
			"AML_100: MADT %s gsi_base=0x%" PRIx32
			" matches more than one namespace device.",
			kind, hit->gsi_base);

	hit->matched = true;
	fwts_log_info(ctx->fw,
		"AML_100: %s matches MADT %s gsi_base=0x%" PRIx32 ".",
		device_path, kind, hit->gsi_base);

	return AE_OK;
}

static unsigned int method_brsi_aml100_unmatched(
	fwts_framework *fw,
	fwts_list *list)
{
	fwts_list_link *item;
	unsigned int n = 0;

	fwts_list_foreach(item, list) {
		method_brsi_aml100_intc *ic =
			fwts_list_data(method_brsi_aml100_intc *, item);

		if (ic->matched)
			continue;

		fwts_log_error(fw,
			"AML_100: MADT %s gsi_base=0x%" PRIx32
			" has no namespace device. PLIC/APLIC namespace "
			"devices MUST be present whenever corresponding "
			"MADT entries are present.",
			method_brsi_aml100_intc_kind(ic->type), ic->gsi_base);
		n++;
	}

	return n;
}

static int method_brsi_aml100(fwts_framework *fw)
{
	method_brsi_aml100_ctx ctx;
	unsigned int intc_cnt;
	unsigned int missing;
	ACPI_STATUS status;

	if (fwts_acpi_find_table(fw, "APIC", 0, &mtable) != FWTS_OK) {
		fwts_skipped(fw,
			"AML_100: could not load the MADT; skipping.");
		return FWTS_OK;
	}

	if (!mtable || mtable->length == 0) {
		fwts_skipped(fw,
			"AML_100: MADT is absent; skipping.");
		return FWTS_OK;
	}
	/*
	 * AML_100: a PLIC (RSCV0001) / APLIC (RSCV0002) namespace
	 * device MUST exist for every corresponding MADT entry.
	 * Match namespace _GSB to MADT GsiBase.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.fw = fw;

	if (method_brsi_aml100_collect_intc(fw, &ctx) != FWTS_OK)
		goto done;

	intc_cnt = fwts_list_len(&ctx.intc_list);
	if (intc_cnt == 0) {
		fwts_skipped(fw,
			"AML_100: no MADT PLIC or APLIC entries; skipping.");
		goto done;
	}

	ctx.type = METHOD_BRSI_INTC_PLIC;
	status = AcpiGetDevices(method_brsi_aml100_intc_hid(ctx.type),
		method_brsi_aml100_walk, &ctx, NULL);

	if (ACPI_SUCCESS(status) || status == AE_NOT_FOUND) {
		ctx.type = METHOD_BRSI_INTC_APLIC;
		status = AcpiGetDevices(method_brsi_aml100_intc_hid(ctx.type),
			method_brsi_aml100_walk, &ctx, NULL);
	}

	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"AML_100: could not enumerate %s (HID %s) devices (%s). "
			"The correlation check was not completed.",
			method_brsi_aml100_intc_kind(ctx.type),
			method_brsi_aml100_intc_hid(ctx.type),
			AcpiFormatException(status));
		goto done;
	}

	missing = method_brsi_aml100_unmatched(fw, &ctx.intc_list);

	if (missing) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "AML_100",
			"%u of %u MADT PLIC/APLIC entries lack a matching "
			"namespace device. PLIC/APLIC namespace devices "
			"MUST be present whenever corresponding MADT "
			"entries are present.",
			missing, intc_cnt);
	} else {
		fwts_passed(fw,
			"AML_100: all %u MADT PLIC/APLIC entries have a "
			"matching namespace device via _GSB. PLIC/APLIC "
			"namespace devices MUST be present whenever "
			"corresponding MADT entries are present.",
			intc_cnt);
	}

done:
	fwts_list_free_items(&ctx.intc_list, free);
	return FWTS_OK;
}

static int options_handler(
	fwts_framework *fw,
	int argc,
	char * const argv[],
	int option_char,
	int long_index)
{
	FWTS_UNUSED(fw);
	FWTS_UNUSED(argc);
	FWTS_UNUSED(argv);

	if (option_char == 0) {
		switch (long_index) {
		case 0:	/* --brs-i-no-os-perf-ctrl */
			no_os_perf_ctrl = true;
			break;
		case 1:	/* --brs-i-no-os-idle-states */
			no_os_idle_states = true;
			break;
		case 2:	/* --brs-i-no-osbus-rtc */
			no_osbus_rtc = true;
			break;

		}
	}
	return FWTS_OK;
}

static fwts_option options[] = {
	{ "brs-i-no-os-perf-ctrl", "", 0,
	  "Declare no OS-directed performance control; AML_040 may be skipped" },
	{ "brs-i-no-os-idle-states", "", 0,
	  "Declare no OS-directed hart idle; AML_050 may be skipped" },
	{ "brs-i-no-osbus-rtc", "", 0,
	  "Declare no RTC on an OS-managed bus; AML_060 may be skipped" },
	{ NULL, NULL, 0, NULL }
};

static fwts_framework_minor_test method_brsi_tests[] = {
	{ method_brsi_aml010,
	  "AML_010: PCIe Root Complex _CRS SHOULD NOT return I/O ranges." },
	{ method_brsi_aml020,
	  "AML_020: _PRS and _SRS methods SHOULD NOT be implemented." },
	{ method_brsi_aml030,
	  "AML_030: per-hart devices MUST be under \\_SB, not \\_PR." },
	{ method_brsi_aml040,
	  "AML_040: OS-directed hart performance control MUST use CPPC (_CPC)." },
	{ method_brsi_aml050,
	  "AML_050: processor idle states MUST be described using _LPI." },
	{ method_brsi_aml060,
	  "AML_060: TAD with _GCP bit 2, _GRT and _SRT if RTC is on an OS-managed bus." },
	{ method_brsi_aml070,
	  "AML_070: TAD MUST work in fwts ACPICA without kernel bus drivers." },
	{ method_brsi_aml080,
	  "AML_080: PLIC and APLIC devices MUST implement _GSB." },
	{ method_brsi_aml090,
	  "AML_090: RSCV0003 UART devices MUST implement UART device properties." },
	{ method_brsi_aml100,
	  "AML_100: PLIC/APLIC namespace devices MUST exist for MADT entries." },
	{ NULL, NULL }
};

static fwts_framework_ops method_brsi_ops = {
	.description     = "RISC-V BRS-I ACPI Methods and Objects test.",
	.init            = method_brsi_init,
	.deinit          = method_brsi_deinit,
	.minor_tests     = method_brsi_tests,
	.options         = options,
	.options_handler = options_handler
};

FWTS_REGISTER("method_brsi", &method_brsi_ops, FWTS_TEST_ANYTIME, FWTS_FLAG_BRSI)

#endif
