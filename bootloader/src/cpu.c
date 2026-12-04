#include "cpu.h"

EFI_STATUS get_enabled_cpu_count(VOID)
{
	EFI_MP_SERVICES_PROTOCOL *mp;
	EFI_STATUS status = uefi_call_wrapper(BS->LocateProtocol, 3, &MpServicesProtocol, NULL, (VOID **)&mp);
	if (EFI_ERROR(status))
		return 0;

	UINTN total;
	UINTN enabled;
	status = uefi_call_wrapper(mp->GetNumberOfProcessors, 3, mp, &total, &enabled);
	return EFI_ERROR(status) ? 0 : enabled;
}