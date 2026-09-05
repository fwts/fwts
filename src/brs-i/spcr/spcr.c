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

#define NS16550_IF			0x12
#define NS16550_HID			"RSCV0003"

static fwts_acpi_table_info *table;
static bool acpi_initialized;
static bool exist_gop;

static int spcr_brsi_init(fwts_framework *fw)
{
	int rc;

	rc = fwts_acpi_find_table(fw, "SPCR", 0, &table);
	if (rc != FWTS_OK) {
		fwts_log_error(fw, "Cannot read ACPI tables.");
		return FWTS_ERROR;
	}

	if (fwts_acpi_init(fw) != FWTS_OK) {
		fwts_log_error(fw, "Cannot initialise ACPI.");
		return FWTS_ERROR;
	}
	acpi_initialized = true;

	return rc;
}

static int spcr_brsi_deinit(fwts_framework *fw)
{
	if (acpi_initialized)
		fwts_acpi_deinit(fw);

	return FWTS_OK;
}

static int spcr_brsi_test1(fwts_framework *fw)
{
	bool have_spcr = (table != NULL && table->length > 0);

	if (have_spcr) {
		fwts_passed(fw,
			"The Serial Port Console Redirection Table (SPCR) is present "
			"on this RISC-V BRS system.");
	} else if (exist_gop) {
		fwts_passed(fw,
			"SPCR is not present, but --brs-i-gop was specified; "
			"ACPI_050 does not require SPCR in this case.");
	} else {
		fwts_warning(fw,
			"No SPCR table found and no evidence of GOP was detected. "
			"This does not prove GOP was unavailable. "
			"If graphics were not exposed via EFI_GRAPHICS_OUTPUT_PROTOCOL, "
			"this is a BRS violation. Re-run with --brs-i-gop if GOP was present.");
	}

	return FWTS_OK;
}


typedef struct {
	fwts_framework *fw;
	uint64_t spcr_base;
	bool matched;
	bool lookup_failed;
	ACPI_HANDLE device;
} ns16550_search;

static ACPI_STATUS spcr_ns16650_match_crs(ACPI_RESOURCE *resource, void *context)
{
	ns16550_search *search = context;
	ACPI_RESOURCE_ADDRESS64 addr64;
	uint64_t base, length;
	ACPI_STATUS status;

	switch (resource->Type) {
	case ACPI_RESOURCE_TYPE_MEMORY24:
		base = resource->Data.Memory24.Minimum << 8;
		length = resource->Data.Memory24.AddressLength << 8;
		break;
	case ACPI_RESOURCE_TYPE_MEMORY32:
		base = resource->Data.Memory32.Minimum;
		length = resource->Data.Memory32.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
		base = resource->Data.FixedMemory32.Address;
		length = resource->Data.FixedMemory32.AddressLength;
		break;
	case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
		if (resource->Data.ExtAddress64.ResourceType != ACPI_MEMORY_RANGE) {
			return AE_OK;
		}
		base = resource->Data.ExtAddress64.Address.Minimum;
		length = resource->Data.ExtAddress64.Address.AddressLength;
		break;
	default:
		status =AcpiResourceToAddress64(
				(ACPI_RESOURCE *)resource, &addr64);
		if (ACPI_FAILURE(status) || (addr64.ResourceType != ACPI_MEMORY_RANGE)) {
			return AE_OK;
		}
		base = addr64.Address.Minimum;
		length = addr64.Address.AddressLength;
		break;
	}

	if (base <= search->spcr_base && search->spcr_base < base + length) {
		search->matched = true;
		return AE_CTRL_TERMINATE;
	}

	return AE_OK;
}

/*
 * AcpiGetDevices() matches both _HID and _CID. Keep walking when _CRS
 * does not describe the same base address as SPCR.
 */
static ACPI_STATUS spcr_ns16650_handle(ACPI_HANDLE handle, uint32_t level,
				      void *context, void **ret_val)
{
	ACPI_STATUS status;
	ns16550_search *search = context;

	FWTS_UNUSED(level);
	FWTS_UNUSED(ret_val);

	status = AcpiWalkResources(handle, "_CRS", spcr_ns16650_match_crs, search);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND)
		search->lookup_failed = true;

	if (!search->matched)
		return AE_OK;

	search->device = handle;
	return AE_CTRL_TERMINATE;
}

static bool spcr_find_ns16650(ns16550_search *search)
{
	ACPI_STATUS status;

	search->matched = false;
	search->device = NULL;
	search->lookup_failed = false;

	status = AcpiGetDevices(NS16550_HID, spcr_ns16650_handle, search, NULL);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND)
		search->lookup_failed = true;

	return search->matched;
}

/*
 * NamespaceString names a device. Check that object, not the first
 * RSCV0003 whose _CRS happens to cover the SPCR base address.
 */
static int spcr_check_named_uart(fwts_framework *fw, ns16550_search *search,
				 const fwts_acpi_table_spcr *spcr, const char *ns)
{
	ACPI_HANDLE device = NULL;
	ACPI_STATUS status;
	fwts_bool hid, cid;

	status = AcpiGetHandle(NULL, ns, &device);
	if (status == AE_NOT_FOUND) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_NO_OBJECT",
			"SPCR NamespaceString \"%s\" does not name an AML object.",
			ns);
		return FWTS_OK;
	}
	if (ACPI_FAILURE(status)) {
		fwts_warning(fw,
			"Could not resolve SPCR NamespaceString \"%s\" (%s). "
			"The RSCV0003 check was not completed.",
			ns, AcpiFormatException(status));
		return FWTS_OK;
	}

	hid = fwts_acpi_object_hid_is(device, NS16550_HID);
	cid = fwts_acpi_object_cid_contains(device, NS16550_HID);

	if (hid == FWTS_TRUE || cid == FWTS_TRUE) {
		if (hid == FWTS_BOOL_ERROR || cid == FWTS_BOOL_ERROR)
			fwts_warning(fw,
				"Could not read %s of SPCR NamespaceString \"%s\". "
				"%s matches %s.",
				hid == FWTS_BOOL_ERROR ? "_HID" : "_CID", ns,
				hid == FWTS_BOOL_ERROR ? "_CID" : "_HID",
				NS16550_HID);
	} else if (hid == FWTS_BOOL_ERROR || cid == FWTS_BOOL_ERROR) {
		fwts_warning(fw,
			"Could not read %s of SPCR NamespaceString \"%s\". "
			"The %s check was not completed.",
			(hid == FWTS_BOOL_ERROR && cid == FWTS_BOOL_ERROR) ?
				"_HID and _CID" :
				hid == FWTS_BOOL_ERROR ? "_HID" : "_CID",
			ns, NS16550_HID);
		return FWTS_OK;
	} else {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_HID",
			"SPCR NamespaceString \"%s\" resolved, but the device "
			"does not have _HID or _CID %s.",
			ns, NS16550_HID);
		return FWTS_OK;
	}

	if (spcr->base_address.address == 0) {
		fwts_log_info(fw,
			"SPCR base address is 0; console redirection is disabled. "
			"NamespaceString \"%s\" has _HID or _CID %s. "
			"Its _CRS is not compared against address 0.",
			ns, NS16550_HID);
		return FWTS_OK;
	}
	if (spcr->base_address.address_space_id != FWTS_GAS_ADDR_SPACE_ID_SYSTEM_MEMORY) {
		fwts_warning(fw, "SPCR base address Address Space ID is 0x%02" PRIx8
			", not System Memory (0x00). RISC-V has no I/O port space, and an "
			"NS16550 UART is memory-mapped. The memory _CRS comparison is skipped.",
			spcr->base_address.address_space_id);
		return FWTS_OK;
	}

	search->device = device;
	search->spcr_base = spcr->base_address.address;
	search->matched = false;
	status = AcpiWalkResources(device, "_CRS", spcr_ns16650_match_crs, search);
	if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
		fwts_warning(fw,
			"Could not walk _CRS of SPCR NamespaceString \"%s\" (%s). "
			"The RSCV0003 check was not completed.",
			ns, AcpiFormatException(status));
		return FWTS_OK;
	}
	if (!search->matched) {
		fwts_warning(fw,
			"SPCR NamespaceString \"%s\" has _HID or _CID %s, but its "
			"_CRS does not cover the SPCR base address 0x%" PRIx64 ". "
			"ACPI_060 requires this AML device. The _CRS comparison is a cross-check.",
			ns, NS16550_HID, (uint64_t)spcr->base_address.address);
		return FWTS_OK;
	}

	fwts_passed(fw,
		"SPCR NamespaceString \"%s\" is an AML device with _HID or _CID %s "
		"whose _CRS covers the SPCR base address 0x%" PRIx64 ".",
		ns, NS16550_HID, (uint64_t)spcr->base_address.address);
	return FWTS_OK;
}

static int spcr_brsi_test2(fwts_framework *fw)
{
	const fwts_acpi_table_spcr *spcr;
	const char *ns;
	ns16550_search search = { .fw = fw };

	if (table == NULL || table->length == 0) {
		fwts_skipped(fw,
			"SPCR table is not present; ACPI_060 applies only when SPCR exists.");
		return FWTS_SKIP;
	}

	if (table->length < sizeof(fwts_acpi_table_header)) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_SIZE",
			"SPCR table is too short to read the header revision.");
		return FWTS_OK;
	}

	spcr = (const fwts_acpi_table_spcr *)table->data;

	fwts_log_info(fw, "SPCR revision: %" PRIu8, spcr->header.revision);
	if (spcr->header.revision < 4) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_REVISION",
			"SPCR revision is %" PRIu8 ", MUST be revision 4 or later "
			"(per ACPI_060).",
			spcr->header.revision);
		return FWTS_OK;
	}

	if (table->length < offsetof(fwts_acpi_table_spcr, namespace_str)) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_NS_SIZE",
			"SPCR table is too short to read the revision-4 NamespaceString "
			"fields (length %" PRIu64 ", need at least %zu).",
			table->length, offsetof(fwts_acpi_table_spcr, namespace_str));
		return FWTS_OK;
	}

	if (spcr->namespace_str_offset < offsetof(fwts_acpi_table_spcr, namespace_str)) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_NS_OFFSET",
			"SPCR NamespaceStringOffset 0x%" PRIx16 " is within the fixed "
			"fields (must be >= %zu).",
			spcr->namespace_str_offset,
			offsetof(fwts_acpi_table_spcr, namespace_str));
		return FWTS_OK;
	}

	if (spcr->namespace_str_offset + spcr->namespace_str_length > table->length) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_NS_BOUNDS",
			"SPCR NamespaceString (offset 0x%" PRIx16 ", length %" PRIu16
			") extends beyond the table (length %" PRIu64 ").",
			spcr->namespace_str_offset, spcr->namespace_str_length,
			table->length);
		return FWTS_OK;
	}

	fwts_log_info(fw, "SPCR Interface Type: 0x%" PRIx8, spcr->interface_type);

	if (spcr->interface_type != NS16550_IF) {
		if (spcr->interface_type == 0 || spcr->interface_type == 1) {
			fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_IF_TYPE",
				"SPCR Interface Type 0x%02" PRIx8 " is NS16550-compatible; "
				"ACPI_060 requires Interface Type 0x12 for NS16550-compatible UARTs.",
				spcr->interface_type);
		} else if (spcr->interface_type != 0x03 && spcr->interface_type != 0x15) {
			fwts_warning(fw,
				"SPCR Interface Type 0x%02" PRIx8 " is not one of the "
				"types listed in BRS §8.3.9 (0x03, 0x12, 0x15).",
				spcr->interface_type);
		} else {
			fwts_passed(fw,
				"SPCR revision is %" PRIu8 " and Interface Type 0x%02" PRIx8
				" is %s. The RSCV0003 device check does not apply.",
				spcr->header.revision, spcr->interface_type,
				spcr->interface_type == 0x03 ?
				"a PL011 UART" : "an SBI console");
		}
		return FWTS_OK;
	}

	fwts_log_info(fw,
		"SPCR Interface Type is 0x12 (16550-compatible with parameters "
		"defined in Generic Address Structure).");

	ns = (const void*)spcr + spcr->namespace_str_offset;
	if (spcr->namespace_str_length == 0 ||
	    memchr(ns, '\0', spcr->namespace_str_length) == NULL) {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_NS_TERM",
			"SPCR NamespaceString is empty or not NUL-terminated "
			"(offset 0x%" PRIx16 ", length %" PRIu16 ").",
			spcr->namespace_str_offset, spcr->namespace_str_length);
		return FWTS_OK;
	}

	if (strcmp(ns, ".") != 0)
		return spcr_check_named_uart(fw, &search, spcr, ns);

	fwts_warning(fw, "SPCR Interface Type is 0x12 but NamespaceString is '.'. "
		"SPCR revision 4 defines '.' as no namespace device. Firmware such as "
		"QEMU may still provide an RSCV0003 device, so this test continues by "
		"matching _CRS to the SPCR base address.");

	if (spcr->base_address.address == 0) {
		fwts_log_info(fw,
			"SPCR base address is 0; console redirection is disabled. "
			"NamespaceString is '.'; no AML device is matched against "
			"address 0.");
		return FWTS_OK;
	}

	if (spcr->base_address.address_space_id != FWTS_GAS_ADDR_SPACE_ID_SYSTEM_MEMORY) {
		fwts_warning(fw, "SPCR base address Address Space ID is 0x%02" PRIx8
			", not System Memory (0x00). RISC-V has no I/O port space, and an "
			"NS16550 UART is memory-mapped. The memory _CRS comparison is skipped.",
			spcr->base_address.address_space_id);
		return FWTS_OK;
	}

	search.spcr_base = spcr->base_address.address;
	if (spcr_find_ns16650(&search)) {
		/*
		 * An earlier RSCV0003 can fail its _CRS walk and a later
		 * one can still cover the SPCR base. Keep both results.
		 */
		if (search.lookup_failed) {
			fwts_warning(fw,
				"A matching AML device with _HID or _CID %s was found, "
				"but the search also failed while reading another "
				"device. The RSCV0003 search was not completed.",
				NS16550_HID);
		}
		fwts_passed(fw,
			"Found a matching AML device object with _HID or _CID %s "
			"whose _CRS covers the SPCR base address.",
			NS16550_HID);
	} else if (search.lookup_failed) {
		fwts_warning(fw,
			"Could not complete the search for an AML device with "
			"_HID or _CID %s. The RSCV0003 check was not completed.",
			NS16550_HID);
	} else {
		fwts_failed(fw, LOG_LEVEL_CRITICAL, "ACPI_060_CRS",
			"SPCR Interface Type 0x12 MUST have a matching AML device "
			"object with _HID or _CID %s whose _CRS covers the SPCR "
			"base address 0x%" PRIx64 " (per ACPI_060).",
			NS16550_HID, (uint64_t)spcr->base_address.address);
	}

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
		case 0:	/* --brs-i-gop */
			exist_gop = true;
			break;
		}
	}
	return FWTS_OK;
}

static fwts_option options[] = {
	{ "brs-i-gop", "", 0,
	  "Platform has implemented GOP (Graphics Output Protocol)" },
	{NULL, NULL, 0, NULL}
};

static fwts_framework_minor_test spcr_brsi_tests[] = {
	{ spcr_brsi_test1, "Check SPCR table presence when GOP is unavailable." },
	{ spcr_brsi_test2, "Check SPCR ACPI_060 revision, interface type and RSCV0003." },
	{ NULL, NULL }
};

static fwts_framework_ops spcr_brsi_ops = {
	.description     = "RISC-V BRS-I SPCR Serial Port Console Redirection Table test.",
	.init            = spcr_brsi_init,
	.deinit          = spcr_brsi_deinit,
	.minor_tests     = spcr_brsi_tests,
	.options         = options,
	.options_handler = options_handler
};

FWTS_REGISTER("spcr_brsi", &spcr_brsi_ops, FWTS_TEST_ANYTIME, FWTS_FLAG_BRSI)

#endif
