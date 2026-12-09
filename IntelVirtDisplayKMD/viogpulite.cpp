/*
 * Copyright (C) 2021 Intel Corporation
 * Copyright (C) 2019-2020 Red Hat, Inc.
 *
 * Written By: Vadim Rozenfeld <vrozenfe@redhat.com>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "helper.h"
#include "driver.h"
#include "viogpulite.h"
#include "baseobj.h"
#include "bitops.h"
#include "qemu_edid.h"
#include "Trace.h"
#include <viogpulite.tmh>
#include "Trace_override.h"

extern "C" {
#include "..\EDIDParser\edidshared.h"
}

#if !DBG
#include "viogpulite.tmh"
#endif

/*
 * Following extern is for edid parser lib to use floating point ops.
 * Define _fltused, since we're not linking against the MS C runtime, but use floats.
 */
extern "C" int _fltused = 0;

static UINT g_InstanceId = 0;

PAGED_CODE_SEG_BEGIN

ScreenInfo::ScreenInfo(void)
{
	TRACING();
	m_ModeInfo = NULL;
	m_ModeNumbers = NULL;
	m_CurrentMode = 0;
	m_CustomMode = 0;
	m_ModeCount = 0;
	for (size_t i = 0; i < FRAMEBUFFER_COUNT; ++i) {
		m_pFrameBuf[i] = NULL;
	}
	m_FrontBufferIndex = 0;
	m_FbSrcAddr = NULL;
	m_FbWidth = 0;
	m_FbHeight = 0;
	m_FbStride = 0;
	m_pCursorBuf = NULL;
	m_FlushCount = 0;
	m_FlushStallCount = 0;
	m_LockOwner = NULL;
	enabled = FALSE;
	RtlZeroMemory(&mode_list, sizeof(output_modelist));
	RtlZeroMemory(&gpu_disp_mode_ext, sizeof(GPU_DISP_MODE_EXT) * MAX_MODELIST_SIZE);
	RtlZeroMemory(&m_DisplayInfoEvent.Header, sizeof(m_DisplayInfoEvent.Header));
	RtlZeroMemory(&m_EdidEvent.Header, sizeof(m_EdidEvent.Header));
	RtlZeroMemory(&m_FlushEvent.Header, sizeof(m_FlushEvent.Header));
	KeInitializeMutex(&m_segmentMutex, 0);
}

ScreenInfo::~ScreenInfo()
{
	TRACING();
	Reset();
	m_CurrentMode = 0;
	m_CustomMode = 0;
	m_ModeCount = 0;
}

void ScreenInfo::Reset()
{
	TRACING();
	if (m_ModeInfo) {
		delete[] m_ModeInfo;
		m_ModeInfo = NULL;
	}
	if (m_ModeNumbers) {
		delete[] m_ModeNumbers;
		m_ModeNumbers = NULL;
	}
	RtlZeroMemory(&mode_list, sizeof(output_modelist));
	mode_list.modelist_size = 0;
	RtlZeroMemory(&gpu_disp_mode_ext, sizeof(GPU_DISP_MODE_EXT) * MAX_MODELIST_SIZE);
}

void ScreenInfo::SwapFramebuffer() { m_FrontBufferIndex = (m_FrontBufferIndex + 1) % FRAMEBUFFER_COUNT; }

UINT ScreenInfo::GetFrameBufferIndex(FrameBufSlot bufSlot)
{
	return (m_FrontBufferIndex + (UINT)bufSlot) % FRAMEBUFFER_COUNT;
}

VioGpuObj *ScreenInfo::GetFrameBufferObj(FrameBufSlot bufSlot) { return m_pFrameBuf[GetFrameBufferIndex(bufSlot)]; }

void ScreenInfo::SetFrameBufferObj(VioGpuObj *buf, FrameBufSlot bufSlot)
{
	ASSERT(buf != NULL);
	m_pFrameBuf[GetFrameBufferIndex(bufSlot)] = buf;
};

VioGpuAdapterLite::VioGpuAdapterLite(_In_ PVOID pvDeviceContext) : IVioGpuAdapterLite(pvDeviceContext)
{
	PAGED_CODE();
	TRACING();

	m_Id = g_InstanceId++;
	m_PendingWorks = 0;
	KeInitializeEvent(&m_ConfigUpdateEvent, SynchronizationEvent, FALSE);
	m_bStopWorkThread = FALSE;
	m_pWorkThread = NULL;
	m_bBlobSupported = FALSE;
	hpd_event = NULL;
	m_u64HostFeatures = 0;
	m_u64GuestFeatures = 0;
	m_u32NumScanouts = 0;
	m_u32NumCapsets = 0;
	RtlZeroMemory(&m_Flags, sizeof(DEVICE_STATUS_FLAG));
	RtlZeroMemory(&m_VioDev, sizeof(VirtIODevice));
	RtlZeroMemory(&m_CurrentModeInfo, sizeof(CURRENT_MODE));
}

VioGpuAdapterLite::~VioGpuAdapterLite(void)
{
	PAGED_CODE();
	TRACING();
	VioGpuAdapterLiteClose();
	HWClose();
	m_Id = 0;
	g_InstanceId--;
}

static BOOLEAN IsSameMode(PVIDEO_MODE_INFORMATION pModeInfo, CURRENT_MODE *pCurrentMode)
{
	TRACING();
	BOOLEAN result = FALSE;

	if (!pModeInfo || !pCurrentMode)
		return result;

	if (pModeInfo->VisScreenWidth == pCurrentMode->DispInfo.Width &&
		pModeInfo->VisScreenHeight == pCurrentMode->DispInfo.Height)
		result = TRUE;

	return result;
}

NTSTATUS VioGpuAdapterLite::SetCurrentModeExt(CURRENT_MODE *pCurrentMode, WDFFILEOBJECT FileObject)
{
	NTSTATUS status = STATUS_UNSUCCESSFUL;

	PAGED_CODE();
	TRACING();

	if (!pCurrentMode) {
		ERR("Mode pointer is NULL\n");
		return status;
	}

	// Adding a lock here to prevent potential memory dereferencing issues,
	// as m_screen is utilized across multiple threads
	KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);
	DBGPRINT("ScreenNum = %d, Mode = %dx%d\n", pCurrentMode->DispInfo.TargetId, pCurrentMode->DispInfo.Width,
			 pCurrentMode->DispInfo.Height);

	for (ULONG idx = 0; idx < m_screen[pCurrentMode->DispInfo.TargetId].GetModeCount(); idx++) {
		status = STATUS_SUCCESS;

		if (!IsSameMode(&m_screen[pCurrentMode->DispInfo.TargetId].m_ModeInfo[idx], pCurrentMode))
			continue;

		RtlCopyMemory(&m_CurrentModeInfo, pCurrentMode, sizeof(CURRENT_MODE));

		UINT targetId = pCurrentMode->DispInfo.TargetId;
		ScreenInfo &scr = m_screen[targetId];

		// A SET_MODE arrives when the UMD has (re)built its staging buffer --
		// including after a swapchain restart, which the UMD can do at any time
		// (DXGI_ERROR_ACCESS_LOST, keyed-mutex abandonment, mode change).
		//
		// The old swapchain may well have had a flush in flight when it was torn
		// down. That completion is never going to be matched up now, so a
		// non-zero m_FlushCount here is stale: leaving it set makes the very
		// next frames hit the back-pressure path and get dropped, which freezes
		// whatever QEMU last scanned out. Clear it so the new swapchain starts
		// from a clean slate.
		if (pCurrentMode->SetMode && scr.m_FlushCount) {
			DBGPRINT("screen %d: SET_MODE with %d stale flush(es) outstanding; clearing back-pressure\n", targetId,
					 scr.m_FlushCount);
			scr.m_FlushCount = 0;
			scr.m_FlushStallCount = 0;
		}

		if (scr.m_FlushCount) {
			// A flush is still outstanding with QEMU. Skip this frame to keep
			// the original back-pressure and avoid overwriting a buffer the
			// host is still reading.
			//
			// If the host never completes the flush (a dropped completion, or a
			// host-side stall while the guest is idle), this counter would stay
			// non-zero and every subsequent frame would be dropped forever,
			// leaving whatever QEMU last scanned out frozen on screen. Bound the
			// wait: after a run of consecutive drops, assume the completion was
			// lost, clear the back-pressure and rebuild the resource so the next
			// present is guaranteed to reach the host.
			scr.m_FlushStallCount++;
			DBGPRINT("For screen %d Pending flush (%d) with Qemu so not sending another request (stall %d)\n", targetId,
					 scr.m_FlushCount, scr.m_FlushStallCount);

			if (scr.m_FlushStallCount >= FLUSH_STALL_LIMIT) {
				ERR("screen %d: flush stalled for %d frames, forcing recovery\n", targetId, scr.m_FlushStallCount);
				scr.m_FlushCount = 0;
				scr.m_FlushStallCount = 0;
				// Force a full rebuild on this pass so the host re-imports the
				// backing rather than continuing to scan out a stale mapping.
				scr.m_FbSrcAddr = NULL;
			} else {
				break;
			}
		} else {
			scr.m_FlushStallCount = 0;
		}

		VioGpuObj *front = scr.GetFrameBufferObj(FrameBufSlot::Front);

		// Reuse a single persistent scanout resource across frames. The UMD
		// funnels every present through one staging buffer, so the guest
		// backing pages are identical frame to frame; reusing the resource
		// avoids the per-frame host dmabuf re-import that triggered
		// wbinvd_on_all_cpus() and the audio jitter.
		//
		// Recreate when the backing actually changes: first present, a new
		// staging address, a new stride, or a resolution change. The backing
		// pointer alone is not sufficient -- on a mode switch the allocator can
		// hand back the same VA, so dimensions/stride must also be checked.
		BOOLEAN backingChanged = (front == NULL) || (scr.m_FbSrcAddr != pCurrentMode->FrameBuffer.Ptr) ||
								 (scr.m_FbWidth != pCurrentMode->DispInfo.Width) ||
								 (scr.m_FbHeight != pCurrentMode->DispInfo.Height) ||
								 (scr.m_FbStride != pCurrentMode->Stride);

		if (backingChanged) {
			if (front != NULL) {
				DestroyFrameBufferSlotObj(targetId, FrameBufSlot::Front, FALSE);
			}
			scr.m_FbSrcAddr = pCurrentMode->FrameBuffer.Ptr;
			scr.m_FbWidth = pCurrentMode->DispInfo.Width;
			scr.m_FbHeight = pCurrentMode->DispInfo.Height;
			scr.m_FbStride = pCurrentMode->Stride;
			CreateFrameBufferObj(&scr.m_ModeInfo[idx], FrameBufSlot::Front, pCurrentMode, FileObject);
			DBGPRINT("screen %d: created persistent framebuffer (%d x %d) stride=%d\n", targetId,
					 scr.m_ModeInfo[idx].VisScreenWidth, scr.m_ModeInfo[idx].VisScreenHeight, pCurrentMode->Stride);
		} else {
			FlushFrameBufferObj(&scr.m_ModeInfo[idx], pCurrentMode);
		}
		break;
	}

	KeReleaseMutex(&m_screen_mutex, FALSE);
	return status;
}

NTSTATUS VioGpuAdapterLite::ReleaseFrameBuffer(UINT32 screen_num)
{
	PAGED_CODE();
	TRACING();

	if (screen_num >= m_u32NumScanouts) {
		ERR("ReleaseFrameBuffer: invalid screen %u\n", screen_num);
		return STATUS_INVALID_PARAMETER;
	}

	// Lock order must match ExecutePresentDisplayZeroCopy: segment mutex first,
	// then the screen mutex taken below.
	KeWaitForMutexObject(&m_screen[screen_num].m_segmentMutex, Executive, KernelMode, FALSE, NULL);
	KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);

	ScreenInfo &scr = m_screen[screen_num];

	DBGPRINT("screen %u: releasing persistent framebuffer (UMD staging buffer going away)\n", screen_num);

	// Point the host at nothing before the backing disappears, so it cannot keep
	// scanning out pages the UMD is about to hand back to D3D11.
	m_CtrlQueue.SetScanout(screen_num, 0, 0, 0, 0, 0);

	if (scr.GetFrameBufferObj(FrameBufSlot::Front) != NULL) {
		DestroyFrameBufferSlotObj(screen_num, FrameBufSlot::Front, FALSE);
	}

	// Unlock/free the MDL built over the UMD's staging pages.
	scr.m_FrameSegment.Close();
	scr.m_LockOwner = NULL;

	// Forget the cached identity so the next present rebuilds from scratch.
	scr.m_FbSrcAddr = NULL;
	scr.m_FbWidth = 0;
	scr.m_FbHeight = 0;
	scr.m_FbStride = 0;

	// Any flush still outstanding refers to the resource just destroyed; its
	// completion will never be matched, so clear the back-pressure.
	scr.m_FlushCount = 0;
	scr.m_FlushStallCount = 0;

	KeReleaseMutex(&m_screen_mutex, FALSE);
	KeReleaseMutex(&scr.m_segmentMutex, FALSE);

	return STATUS_SUCCESS;
}
/*++

Routine Description :

	Releases frame buffers locked on behalf of the specified file object.
	Called during file cleanup so user pages are unlocked if the client
	closes its handle without sending IOCTL_INTELVIRTDISPLAY_RELEASE_FB.
	This prevents the locked MDL from outliving the owning process and
	causing PROCESS_HAS_LOCKED_PAGES.

Arguments :

	FileObject - The WDF file object whose frame buffers should be released		.

Return Value :

	None.

--*/

VOID VioGpuAdapterLite::ReleaseFrameBuffersForFileObject(_In_ WDFFILEOBJECT FileObject)
{
	PAGED_CODE();
	TRACING();

	if (FileObject == NULL) {
		return;
	}

	// Safety net for PROCESS_HAS_LOCKED_PAGES: if the handle that locked a
	// screen's staging buffer is closing (gracefully, or because its process
	// is being force-terminated during device disable/uninstall) without ever
	// sending IOCTL_INTELVIRTDISPLAY_RELEASE_FB, release it here instead of
	// letting the MDL outlive the process's address space.
	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {
		if (m_screen[i].m_LockOwner == FileObject) {
			DBGPRINT("screen %u: owning file object closing without RELEASE_FB, releasing framebuffer\n", i);
			ReleaseFrameBuffer(i);
		}
	}
}

NTSTATUS VioGpuAdapterLite::VioGpuAdapterLiteInit()
{
	PAGED_CODE();
	NTSTATUS status = STATUS_SUCCESS;

	TRACING();

	if (IsHardwareInit()) {
		DBGPRINT("Already Initialized\n");
		VioGpuDbgBreak();
		return status;
	}

	KeInitializeMutex(&m_screen_mutex, 0);

	status = VirtIoDeviceInit();
	if (!NT_SUCCESS(status)) {
		DBGPRINT("Failed to initialize virtio device, error %x\n", status);
		VioGpuDbgBreak();
		return status;
	}

	m_u64HostFeatures = virtio_get_features(&m_VioDev);
	m_u64GuestFeatures = 0;
	do {
		struct virtqueue *vqs[2];
		if (!AckFeature(VIRTIO_F_VERSION_1)) {
			status = STATUS_UNSUCCESSFUL;
			break;
		}
#if (NTDDI_VERSION >= NTDDI_WIN10)
		AckFeature(VIRTIO_F_ACCESS_PLATFORM);
#endif
		status = virtio_set_features(&m_VioDev, m_u64GuestFeatures);
		if (!NT_SUCCESS(status)) {
			ERR("virtio_set_features failed with %x\n", status);
			VioGpuDbgBreak();
			break;
		}

		status = virtio_find_queues(&m_VioDev, 2, vqs);
		if (!NT_SUCCESS(status)) {
			ERR("virtio_find_queues failed with error %x\n", status);
			VioGpuDbgBreak();
			break;
		}

		if (!m_CtrlQueue.Init(&m_VioDev, vqs[0], 0) || !m_CursorQueue.Init(&m_VioDev, vqs[1], 1)) {
			ERR("Failed to initialize virtio queues\n");
			status = STATUS_INSUFFICIENT_RESOURCES;
			VioGpuDbgBreak();
			break;
		}

		// In HPD thread we are handling the display arrival and departure in runtime,
		// So setting m_u32NumScanouts as 4 always.
		m_u32NumScanouts = MAX_SCAN_OUT;

		virtio_get_config(&m_VioDev, FIELD_OFFSET(GPU_CONFIG, num_capsets), &m_u32NumCapsets, sizeof(m_u32NumCapsets));
	} while (0);
	if (status == STATUS_SUCCESS) {
		virtio_device_ready(&m_VioDev);
		SetHardwareInit(TRUE);
	} else {
		virtio_add_status(&m_VioDev, VIRTIO_CONFIG_S_FAILED);
		VioGpuDbgBreak();
	}

	/*
	 * We need to check if Qemu supports Blob resources for this virtio device
	 * and we also allow the KMD to turn off this capability independently by a
	 * #define as well
	 */
	if (virtio_is_feature_enabled(m_u64HostFeatures, VIRTIO_GPU_F_RESOURCE_BLOB) && USE_BLOB_RESOURCE) {
		m_bBlobSupported = TRUE;
	} else {
		m_bBlobSupported = FALSE;
	}

	return status;
}

void VioGpuAdapterLite::VioGpuAdapterLiteClose()
{
	PAGED_CODE();
	TRACING();

	if (IsHardwareInit()) {
		SetHardwareInit(FALSE);

		virtio_device_reset(&m_VioDev);
		virtio_delete_queues(&m_VioDev);
		m_CtrlQueue.Close();
		m_CursorQueue.Close();
		virtio_device_shutdown(&m_VioDev);
		m_CurrentModeInfo.Flags.FrameBufferIsActive = FALSE;
		m_CurrentModeInfo.FrameBuffer.Ptr = NULL;
		if (hpd_event) {
			ObDereferenceObject(hpd_event);
			hpd_event = NULL;
		}
	}
}

NTSTATUS VioGpuAdapterLite::SetPowerState(DEVICE_POWER_STATE DevicePowerState)
{
	PAGED_CODE();
	TRACING();
	DBGPRINT("DevicePowerState = %d\n", DevicePowerState);

	switch (DevicePowerState) {
	case PowerDeviceUnspecified:
	case PowerDeviceD0: {
		VioGpuAdapterLiteInit();
		KeSetEvent(&m_ConfigUpdateEvent, IO_NO_INCREMENT, FALSE);
	} break;
	case PowerDeviceD1:
	case PowerDeviceD2:
	case PowerDeviceD3: {
		VioGpuAdapterLiteClose();
		HWClose();
	} break;
	}
	return STATUS_SUCCESS;
}

BOOLEAN VioGpuAdapterLite::AckFeature(UINT64 Feature)
{
	PAGED_CODE();
	TRACING();
	if (virtio_is_feature_enabled(m_u64HostFeatures, Feature)) {
		virtio_feature_enable(m_u64GuestFeatures, Feature);
		return TRUE;
	}
	return FALSE;
}

static EDID_V1 g_gpu_edid = {
	{0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00},
	{0x49, 0x14},
	{0x34, 0x12},
	{0x00, 0x00, 0x00, 0x00},
	{0xff, 0x1d},
	0x01,
	0x04,
	{0xa3, 0x00, 0x00, 0x78, 0x22, 0xEE, 0x95, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54, 0x00, 0x00,
	 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01},
	{0x6c, 0x20, 0x80, 0x30, 0x42, 0x00, 0x32, 0x30, 0x40, 0xc0, 0x13, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e},
	{0x00, 0x00, 0x00, 0xFD, 0x00, 0x32, 0x7D, 0x1E, 0xA0, 0x78, 0x01, 0x0A, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20},
	{0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
	{0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
	0x00,
	0x00,
};

NTSTATUS VioGpuAdapterLite::VirtIoDeviceInit()
{
	PAGED_CODE();
	TRACING();
	return virtio_device_initialize(&m_VioDev, &VioGpuSystemOps, this, m_PciResources.IsMSIEnabled());
}

PBYTE VioGpuAdapterLite::GetEdidData(UINT Id)
{
	PAGED_CODE();
	TRACING();

	if (Id >= m_u32NumScanouts) {
		ERR("GetEdidData: Id=%u out of range (NumScanouts=%u)\n", Id, m_u32NumScanouts);
		return (PBYTE)(&g_gpu_edid);
	}

	PBYTE ret;
	if (m_bEDID) {
		KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);
		ret = m_screen[Id].m_EDIDs;
		KeReleaseMutex(&m_screen_mutex, FALSE);
	} else {
		ret = (PBYTE)(&g_gpu_edid);
	}
	return ret;
}

NTSTATUS VioGpuAdapterLite::HWInit(WDFCMRESLIST pResList, DXGK_DISPLAY_INFORMATION *pDispInfo)
{
	PAGED_CODE();

	NTSTATUS status = STATUS_SUCCESS;
	HANDLE threadHandle = 0;
	TRACING();
	UINT size = 0;

	if (!pResList || !pDispInfo) {
		ERR("Invalid arguments!\n");
		return STATUS_UNSUCCESSFUL;
	}

	do {
		if (!m_PciResources.Init(this->m_pvDeviceContext, pResList)) {
			ERR("Incomplete resources\n");
			VioGpuDbgBreak();
			break;
		}

		status = VioGpuAdapterLiteInit();
		if (!NT_SUCCESS(status)) {
			ERR("Failed initialize adapter %x\n", status);
			VioGpuDbgBreak();
			break;
		}

		size = m_CtrlQueue.QueryAllocation() + m_CursorQueue.QueryAllocation();
		DBGPRINT("size %d\n", size);
		ASSERT(size);

		if (!m_GpuBuf.Init(size)) {
			ERR("Failed to initialize buffers\n");
			VioGpuDbgBreak();
			break;
		}

		m_CtrlQueue.SetGpuBuf(&m_GpuBuf);
		m_CursorQueue.SetGpuBuf(&m_GpuBuf);

		if (!m_Idr.Init(1)) {
			ERR("Failed to initialize id generator\n");
			VioGpuDbgBreak();
			break;
		}

	} while (0);
	// Exit immediately if initialization failed inside the block above
	if (!NT_SUCCESS(status)) {
		ERR("HWInit: device initialization failed with %x, aborting\n", status);
		virtio_add_status(&m_VioDev, VIRTIO_CONFIG_S_FAILED);
		VioGpuAdapterLiteClose();
		return status;
	}

	status =
		PsCreateSystemThread(&threadHandle, (ACCESS_MASK)0, NULL, (HANDLE)0, NULL, VioGpuAdapterLite::ThreadWork, this);

	if (!NT_SUCCESS(status)) {
		ERR("Failed to create system thread, status %x\n", status);
		VioGpuDbgBreak();
		return status;
	}
	ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID *)(&m_pWorkThread), NULL);

	ZwClose(threadHandle);

	status = GetModeList(pDispInfo);
	if (!NT_SUCCESS(status)) {
		ERR("GetModeList failed with %x\n", status);
		VioGpuDbgBreak();
	}

	PHYSICAL_ADDRESS fb_pa = m_PciResources.GetPciBar(0)->GetPA();
	UINT fb_size = (UINT)m_PciResources.GetPciBar(0)->GetSize();
	UINT req_size = pDispInfo->Pitch * pDispInfo->Height;
	req_size = max(req_size, fb_size);
	// FIXME!!! update and validate size properly
	req_size = max(0x800000, req_size);

	if (fb_pa.QuadPart == 0 || fb_size < req_size) {
		fb_pa.QuadPart = 0;
		fb_size = req_size;
	}

	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {
		if (!m_screen[i].m_FrameSegment.Init(req_size, NULL)) {
			ERR("Failed to allocate FB memory segment\n");
			status = STATUS_INSUFFICIENT_RESOURCES;
			VioGpuDbgBreak();
			return status;
		}
	}

	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {
		if (!m_screen[i].m_CursorSegment.Init(POINTER_SIZE * POINTER_SIZE * 4, NULL)) {
			ERR("failed to allocate Cursor memory segment\n");
			status = STATUS_INSUFFICIENT_RESOURCES;
			VioGpuDbgBreak();
			return status;
		}
	}

	return status;
}

NTSTATUS VioGpuAdapterLite::HWClose(void)
{
	PAGED_CODE();
	TRACING();
	SetHardwareInit(FALSE);

	LARGE_INTEGER timeout = {0};
	timeout.QuadPart = Int32x32To64(1000, -10000);

	if (m_pWorkThread) {
		m_bStopWorkThread = TRUE;
		KeSetEvent(&m_ConfigUpdateEvent, IO_NO_INCREMENT, FALSE);

		if (KeWaitForSingleObject(m_pWorkThread, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
			ERR("---> Failed to exit the worker thread\n");
			VioGpuDbgBreak();
		}

		ObDereferenceObject(m_pWorkThread);
		m_pWorkThread = NULL;
	}
	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {
		if (m_screen[i].m_FrameSegment.GetFbVAddr()) {
			m_screen[i].m_FrameSegment.Close();
			m_screen[i].m_LockOwner = NULL;
		}
		if (m_screen[i].m_CursorSegment.GetFbVAddr()) {
			m_screen[i].m_CursorSegment.Close();
		}
	}
	return STATUS_SUCCESS;
}

BOOLEAN FindUpdateRect(_In_ ULONG NumMoves, _In_ D3DKMT_MOVE_RECT *pMoves, _In_ ULONG NumDirtyRects,
					   _In_ PRECT pDirtyRect, _In_ D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation,
					   _Out_ PRECT pUpdateRect)
{
	PAGED_CODE();
	TRACING();
	UNREFERENCED_PARAMETER(Rotation);
	BOOLEAN updated = FALSE;
	for (ULONG i = 0; i < NumMoves; i++) {
		PRECT pRect = &pMoves[i].DestRect;
		if (!updated) {
			*pUpdateRect = *pRect;
			updated = TRUE;
		} else {
			pUpdateRect->bottom = max(pRect->bottom, pUpdateRect->bottom);
			pUpdateRect->left = min(pRect->left, pUpdateRect->left);
			pUpdateRect->right = max(pRect->right, pUpdateRect->right);
			pUpdateRect->top = min(pRect->top, pUpdateRect->top);
		}
	}
	for (ULONG i = 0; i < NumDirtyRects; i++) {
		PRECT pRect = &pDirtyRect[i];
		if (!updated) {
			*pUpdateRect = *pRect;
			updated = TRUE;
		} else {
			pUpdateRect->bottom = max(pRect->bottom, pUpdateRect->bottom);
			pUpdateRect->left = min(pRect->left, pUpdateRect->left);
			pUpdateRect->right = max(pRect->right, pUpdateRect->right);
			pUpdateRect->top = min(pRect->top, pUpdateRect->top);
		}
	}
	if (Rotation == D3DKMDT_VPPR_ROTATE90 || Rotation == D3DKMDT_VPPR_ROTATE270) {
	}
	return updated;
}

NTSTATUS VioGpuAdapterLite::ExecutePresentDisplayZeroCopy(_In_ BYTE *SrcAddr, _In_ UINT SrcBytesPerPixel,
														  _In_ LONG SrcPitch, _In_ UINT SrcWidth, _In_ UINT SrcHeight,
														  _In_ UINT ScreenNum, _In_ UINT Stride,
														  WDFFILEOBJECT FileObject)
{
	PAGED_CODE();
	TRACING();
	UNREFERENCED_PARAMETER(SrcBytesPerPixel);

	CURRENT_MODE tempCurrentMode = {0};
	tempCurrentMode.DispInfo.Width = SrcWidth;
	tempCurrentMode.DispInfo.Height = SrcHeight;
	tempCurrentMode.DispInfo.Pitch = SrcPitch;
	tempCurrentMode.DispInfo.TargetId = ScreenNum;
	tempCurrentMode.DispInfo.ColorFormat = D3DDDIFMT_X8R8G8B8;
	tempCurrentMode.FrameBuffer.Ptr = SrcAddr;
	tempCurrentMode.Stride = Stride;

	// Lock order: m_segmentMutex must always be acquired BEFORE m_screen_mutex
	// (m_screen_mutex is acquired inside SetCurrentModeExt).
	// Inverting this order on any new call site will cause deadlock.
	KeWaitForMutexObject(&m_screen[ScreenNum].m_segmentMutex, Executive, KernelMode, FALSE, NULL);
	NTSTATUS status = SetCurrentModeExt(&tempCurrentMode, FileObject);

	// The scanout resource is persistent: it is created once and its guest
	// backing pages are handed to the host (AttachBacking / udmabuf) for the
	// lifetime of the resource. Do NOT call Close(ScreenNum) here, as that would
	// call MmUnlockPages()/IoFreeMdl() and release those pages while QEMU is
	// still importing them. Unlocked pages can be paged out or repurposed by
	// Windows when idle, causing major screen corruption when cursor/mouse events
	// trigger a redraw. The segment is unlocked only when the resource is
	// recreated (mode/resolution change) or on adapter teardown.
	KeReleaseMutex(&m_screen[ScreenNum].m_segmentMutex, FALSE);

	return status;
}

VOID VioGpuAdapterLite::BlackOutScreen(CURRENT_MODE *pCurrentMod)
{
	PAGED_CODE();
	TRACING();

	if (pCurrentMod->Flags.FrameBufferIsActive) {
		UINT ScreenHeight = pCurrentMod->DispInfo.Height;
		UINT ScreenPitch = pCurrentMod->DispInfo.Pitch;
		BYTE *pDst = (BYTE *)pCurrentMod->FrameBuffer.Ptr;
		UINT resid = 0;

		if (pDst) {
			RtlZeroMemory(pDst, ScreenHeight * ScreenPitch);
		}

		KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);

		VioGpuObj *frontBuf = m_screen[pCurrentMod->DispInfo.TargetId].GetFrameBufferObj(FrameBufSlot::Front);
		if (frontBuf == NULL) {
			ERR("BlackOutScreen: front framebuffer is NULL for screen %d\n", pCurrentMod->DispInfo.TargetId);
			KeReleaseMutex(&m_screen_mutex, FALSE);
			return;
		}

		resid = frontBuf->GetId();
		m_CtrlQueue.TransferToHost2D(resid, 0UL, pCurrentMod->DispInfo.Width, pCurrentMod->DispInfo.Height, 0, 0, NULL);
		m_screen[pCurrentMod->DispInfo.TargetId].m_FlushCount++;
		m_CtrlQueue.ResFlush(resid, pCurrentMod->DispInfo.Width, pCurrentMod->DispInfo.Height, 0, 0,
							 pCurrentMod->DispInfo.TargetId, &m_screen[pCurrentMod->DispInfo.TargetId].m_FlushEvent);
		KeReleaseMutex(&m_screen_mutex, FALSE);
	}
}

NTSTATUS VioGpuAdapterLite::SetPointerShape(_In_ CONST POINTER_SHAPE *pSetPointerShape, _In_ CONST UINT cf,
											_In_ CONST UINT cursor_visible)
{
	PAGED_CODE();
	UNREFERENCED_PARAMETER(cf);
	UNREFERENCED_PARAMETER(cursor_visible);

	TRACING();

	// Adding a lock here to prevent potential memory dereferencing issues,
	// as m_screen is utilized across multiple threads
	KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);
	DestroyCursor(pSetPointerShape->pointer.VidPnSourceId);
	if (CreateCursor(pSetPointerShape, cf)) {
		PGPU_UPDATE_CURSOR crsr;
		PGPU_VBUFFER vbuf;
		UINT ret = 0;
		crsr = (PGPU_UPDATE_CURSOR)m_CursorQueue.AllocCursor(&vbuf);
		if (!crsr) {
			ERR("Couldn't allocate %ld bytes of cursor memory\n", sizeof(*crsr));
			KeReleaseMutex(&m_screen_mutex, FALSE);
			return STATUS_UNSUCCESSFUL;
		}
		RtlZeroMemory(crsr, sizeof(*crsr));

		crsr->pos.scanout_id = pSetPointerShape->pointer.VidPnSourceId;
		crsr->hdr.type = VIRTIO_GPU_CMD_UPDATE_CURSOR;
		crsr->resource_id = m_screen[pSetPointerShape->pointer.VidPnSourceId].m_pCursorBuf->GetId();
		crsr->pos.x = pSetPointerShape->X;
		crsr->pos.y = pSetPointerShape->Y;
		crsr->hot_x = pSetPointerShape->pointer.XHot;
		crsr->hot_y = pSetPointerShape->pointer.YHot;
		ret = m_CursorQueue.QueueCursor(vbuf);
		DBGPRINT("vbuf = %p, ret = %d\n", vbuf, ret);
		// m_CursorSegment is not closed here: its lifetime is managed by HWInit/HWClose,
		// and m_pCursorBuf still holds a reference to it via m_pSegment.
		KeReleaseMutex(&m_screen_mutex, FALSE);
		if (ret == 0) {
			return STATUS_SUCCESS;
		}
	} else {
		KeReleaseMutex(&m_screen_mutex, FALSE);
	}
	ERR("Failed to create cursor\n");
	return STATUS_UNSUCCESSFUL;
}

NTSTATUS VioGpuAdapterLite::SetPointerPosition(_In_ CONST DXGKARG_SETPOINTERPOSITION *pSetPointerPosition)
{
	PAGED_CODE();
	TRACING();

	// Adding a lock here to prevent potential memory dereferencing issues,
	// as m_screen is utilized across multiple threads
	KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);
	VioGpuObj *cursorBuf = m_screen[pSetPointerPosition->VidPnSourceId].m_pCursorBuf;
	if (cursorBuf != NULL) {
		PGPU_UPDATE_CURSOR crsr;
		PGPU_VBUFFER vbuf;
		UINT ret = 0;
		crsr = (PGPU_UPDATE_CURSOR)m_CursorQueue.AllocCursor(&vbuf);
		if (!crsr) {
			ERR("Couldn't allocate %ld bytes of cursor memory\n", sizeof(*crsr));
			KeReleaseMutex(&m_screen_mutex, FALSE);
			return STATUS_UNSUCCESSFUL;
		}
		RtlZeroMemory(crsr, sizeof(*crsr));

		crsr->pos.scanout_id = pSetPointerPosition->VidPnSourceId;
		crsr->hdr.type = VIRTIO_GPU_CMD_MOVE_CURSOR;
		crsr->resource_id = cursorBuf->GetId();
		crsr->pos.x = pSetPointerPosition->X;
		crsr->pos.y = pSetPointerPosition->Y;

		ret = m_CursorQueue.QueueCursor(vbuf);
		DBGPRINT("vbuf = %p, ret = %d\n", vbuf, ret);
		KeReleaseMutex(&m_screen_mutex, FALSE);
		if (ret == 0) {
			return STATUS_SUCCESS;
		}
	} else {
		KeReleaseMutex(&m_screen_mutex, FALSE);
	}
	return STATUS_UNSUCCESSFUL;
}

BOOLEAN VioGpuAdapterLite::GetDisplayInfo(UINT32 screen_num)
{
	PAGED_CODE();
	TRACING();

	PGPU_VBUFFER vbuf = NULL;
	ULONG xres = 0;
	ULONG yres = 0;

	if (m_CtrlQueue.AskDisplayInfo(&vbuf, &m_screen[screen_num].m_DisplayInfoEvent)) {
		m_screen[screen_num].enabled = m_CtrlQueue.GetDisplayInfo(vbuf, screen_num, &xres, &yres);
		DBGPRINT("Screen %d status = %s\n", screen_num, (m_screen[screen_num].enabled) ? "Enabled" : "Disabled");
		m_CtrlQueue.ReleaseBuffer(vbuf);
		if (xres && yres) {
			DBGPRINT("(%dx%d)\n", xres, yres);
			m_screen[screen_num].SetCustomDisplay((USHORT)xres, (USHORT)yres);
		}
	}
	return TRUE;
}

void VioGpuAdapterLite::ProcessEdid(UINT32 screen_num)
{
	PAGED_CODE();
	TRACING();
	if (virtio_is_feature_enabled(m_u64HostFeatures, VIRTIO_GPU_F_EDID)) {
		GetEdids(screen_num);
		AddEdidModes(screen_num);
	} else {
		return;
	}
}

BOOLEAN VioGpuAdapterLite::GetEdids(UINT32 screen_num)
{
	PAGED_CODE();

	TRACING();

	PGPU_VBUFFER vbuf = NULL;

	// Adding a lock here to prevent potential memory dereferencing issues,
	// as m_screen is utilized across multiple threads
	KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);
	if (m_CtrlQueue.AskEdidInfo(&vbuf, screen_num, &m_screen[screen_num].m_EdidEvent) &&
		m_CtrlQueue.GetEdidInfo(vbuf, screen_num, m_screen[screen_num].m_EDIDs)) {
		m_bEDID = TRUE;
	}
	KeReleaseMutex(&m_screen_mutex, FALSE);
	m_CtrlQueue.ReleaseBuffer(vbuf);

	return TRUE;
}

GPU_DISP_MODE gpu_disp_modes[16] = {
	{640, 480}, {800, 600}, {1024, 768}, {1920, 1080}, {1920, 1200}, {2560, 1600}, {2560, 1440}, {3840, 2160}, {0, 0},
};

VOID VioGpuAdapterLite::CopyResolution(UINT32 screen_num, struct edid_info *edata)
{
	TRACING();
	/* Safety: only copy up to the consumer-side buffer capacity */
	unsigned int limit = edata->mode_size;
	if (limit > MODE_LIST_MAX_SIZE) {
		ERR("Mode size exceeds maximum allowed size. Clamping to MODE_LIST_MAX_SIZE.\n");
		limit = MODE_LIST_MAX_SIZE;
	}

	for (unsigned int i = 0; i < limit; i++) {
		edata->mode_list[i].width = m_screen[screen_num].gpu_disp_mode_ext[i].XResolution;
		edata->mode_list[i].height = m_screen[screen_num].gpu_disp_mode_ext[i].YResolution;
		edata->mode_list[i].refreshrate = m_screen[screen_num].gpu_disp_mode_ext[i].refresh;
	}
}

void VioGpuAdapterLite::AddEdidModes(UINT32 screen_num)
{
	PAGED_CODE();
	TRACING();

	if (parse_edid_data(GetEdidData(screen_num), &m_screen[screen_num].mode_list) != 0) {
		for (unsigned int i = 0; i < QEMU_MODELIST_SIZE; i++) {
			m_screen[screen_num].gpu_disp_mode_ext[i].XResolution = (USHORT)qemu_modelist[i].x;
			m_screen[screen_num].gpu_disp_mode_ext[i].YResolution = (USHORT)qemu_modelist[i].y;
			m_screen[screen_num].gpu_disp_mode_ext[i].refresh = qemu_modelist[i].rr;
		}
	} else {
		/* Clamp to MAX_MODELIST_SIZE to prevent writing past gpu_disp_mode_ext[] */
		unsigned int limit = m_screen[screen_num].mode_list.modelist_size;
		if (limit > OUTPUT_MODELIST_SIZE) {
			ERR("Modelist size exceeds maximum allowed size. Clamping to OUTPUT_MODELIST_SIZE.\n");
			limit = OUTPUT_MODELIST_SIZE;
		}

		for (unsigned int i = 0; i < limit; i++) {
			m_screen[screen_num].gpu_disp_mode_ext[i].XResolution =
				(USHORT)m_screen[screen_num].mode_list.modelist[i].width;
			m_screen[screen_num].gpu_disp_mode_ext[i].YResolution =
				(USHORT)m_screen[screen_num].mode_list.modelist[i].height;
			m_screen[screen_num].gpu_disp_mode_ext[i].refresh = m_screen[screen_num].mode_list.modelist[i].refresh_rate;
		}
	}
}

void ScreenInfo::SetVideoModeInfo(UINT Idx, PGPU_DISP_MODE_EXT pModeInfo)
{
	PAGED_CODE();
	TRACING();
	PVIDEO_MODE_INFORMATION pMode = NULL;

	pMode = &m_ModeInfo[Idx];
	pMode->Length = sizeof(VIDEO_MODE_INFORMATION);
	pMode->ModeIndex = Idx;
	pMode->VisScreenWidth = pModeInfo->XResolution;
	pMode->VisScreenHeight = pModeInfo->YResolution;
}

void ScreenInfo::SetCustomDisplay(_In_ USHORT xres, _In_ USHORT yres)
{
	PAGED_CODE();
	TRACING();
	GPU_DISP_MODE_EXT tmpModeInfo = {0};

	if (xres < MIN_WIDTH_SIZE || yres < MIN_HEIGHT_SIZE) {
		WARNING("(%dx%d) less than (%dx%d)\n", xres, yres, MIN_WIDTH_SIZE, MIN_HEIGHT_SIZE);
	}
	tmpModeInfo.XResolution = max(MIN_WIDTH_SIZE, xres);
	tmpModeInfo.YResolution = max(MIN_HEIGHT_SIZE, yres);

	m_CustomMode = (USHORT)((m_CustomMode == m_ModeCount - 1) ? m_ModeCount - 2 : m_ModeCount - 1);

	DBGPRINT("%d (%dx%d)\n", m_CustomMode, tmpModeInfo.XResolution, tmpModeInfo.YResolution);

	SetVideoModeInfo(m_CustomMode, &tmpModeInfo);
}

NTSTATUS VioGpuAdapterLite::GetModeList(DXGK_DISPLAY_INFORMATION *pDispInfo)
{
	PAGED_CODE();

	NTSTATUS Status = STATUS_SUCCESS;

	TRACING();

	// Adding a lock here to prevent potential memory dereferencing issues,
	// as m_screen is utilized across multiple threads
	KeWaitForMutexObject(&m_screen_mutex, Executive, KernelMode, FALSE, NULL);
	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {

		UINT ModeCount = 0;
		m_screen[i].Reset();

		ProcessEdid(i);
		while ((ModeCount < MAX_MODELIST_SIZE) &&
			   (m_screen[i].gpu_disp_mode_ext[ModeCount].XResolution >= MIN_WIDTH_SIZE) &&
			   (m_screen[i].gpu_disp_mode_ext[ModeCount].YResolution >= MIN_HEIGHT_SIZE))
			ModeCount++;

		ModeCount += 2;
		m_screen[i].m_ModeInfo = new (PagedPool) VIDEO_MODE_INFORMATION[ModeCount];
		if (!m_screen[i].m_ModeInfo) {
			Status = STATUS_NO_MEMORY;
			ERR("VioGpuAdapterLite::GetModeList failed to allocate m_ModeInfo memory\n");
			KeReleaseMutex(&m_screen_mutex, FALSE);
			return Status;
		}
		RtlZeroMemory(m_screen[i].m_ModeInfo, sizeof(VIDEO_MODE_INFORMATION) * ModeCount);

		m_screen[i].m_ModeNumbers = new (PagedPool) USHORT[ModeCount];
		if (!m_screen[i].m_ModeNumbers) {
			Status = STATUS_NO_MEMORY;
			ERR("VioGpuAdapterLite::GetModeList failed to allocate m_ModeNumbers memory\n");
			KeReleaseMutex(&m_screen_mutex, FALSE);
			return Status;
		}
		RtlZeroMemory(m_screen[i].m_ModeNumbers, sizeof(USHORT) * ModeCount);
		m_screen[i].m_CurrentMode = 0;
		DBGPRINT("Screen = %d, m_ModeInfo = 0x%p, m_ModeNumbers = 0x%p\n", i, m_screen[i].m_ModeInfo,
				 m_screen[i].m_ModeNumbers);

		pDispInfo->Height = max(pDispInfo->Height, MIN_HEIGHT_SIZE);
		pDispInfo->Width = max(pDispInfo->Width, MIN_WIDTH_SIZE);
		pDispInfo->ColorFormat = D3DDDIFMT_X8R8G8B8;
		pDispInfo->Pitch = (BPPFromPixelFormat(pDispInfo->ColorFormat) / BITS_PER_BYTE) * pDispInfo->Width;

		USHORT SuitableModeCount;
		USHORT CurrentMode;

		for (CurrentMode = 0, SuitableModeCount = 0; CurrentMode < ModeCount - 2; CurrentMode++) {

			PGPU_DISP_MODE_EXT tmpModeInfo = &m_screen[i].gpu_disp_mode_ext[CurrentMode];

			DBGPRINT("modes[%d] x_res = %d, y_res = %d\n", CurrentMode, tmpModeInfo->XResolution,
					 tmpModeInfo->YResolution);

			if (tmpModeInfo->XResolution >= pDispInfo->Width && tmpModeInfo->YResolution >= pDispInfo->Height) {
				m_screen[i].m_ModeNumbers[SuitableModeCount] = SuitableModeCount;
				m_screen[i].SetVideoModeInfo(SuitableModeCount, tmpModeInfo);
				if (tmpModeInfo->XResolution == NOM_WIDTH_SIZE && tmpModeInfo->YResolution == NOM_HEIGHT_SIZE) {
					m_screen[i].m_CurrentMode = SuitableModeCount;
				}
				SuitableModeCount++;
			}
		}

		if (SuitableModeCount == 0) {
			ERR("No video modes supported\n");
			Status = STATUS_UNSUCCESSFUL;
		}

		m_screen[i].m_CustomMode = SuitableModeCount;
		for (CurrentMode = SuitableModeCount; CurrentMode < SuitableModeCount + 2; CurrentMode++) {
			m_screen[i].m_ModeNumbers[CurrentMode] = CurrentMode;
			memcpy(&m_screen[i].m_ModeInfo[CurrentMode], &m_screen[i].m_ModeInfo[m_screen[i].m_CurrentMode],
				   sizeof(VIDEO_MODE_INFORMATION));
		}

		m_screen[i].m_ModeCount = SuitableModeCount + 2;
		DBGPRINT("ModeCount filtered %d\n", m_screen[i].m_ModeCount);

		GetDisplayInfo(i);

		for (ULONG idx = 0; idx < m_screen[i].GetModeCount(); idx++) {
			DBGPRINT("type %x, XRes = %d, YRes = %d\n", m_screen[i].m_ModeNumbers[idx],
					 m_screen[i].m_ModeInfo[idx].VisScreenWidth, m_screen[i].m_ModeInfo[idx].VisScreenHeight);
		}
	}
	KeReleaseMutex(&m_screen_mutex, FALSE);
	return Status;
}
PAGED_CODE_SEG_END

BOOLEAN VioGpuAdapterLite::InterruptRoutine(_In_ ULONG MessageNumber)
{
	TRACING();
	DBGPRINT("MessageNumber = %d\n", MessageNumber);
	BOOLEAN serviced = TRUE;
	ULONG intReason = 0;
	PDEVICE_CONTEXT pDevcieContext = (PDEVICE_CONTEXT)this->m_pvDeviceContext;

	if (m_PciResources.IsMSIEnabled()) {
		switch (MessageNumber) {
		case 0:
			intReason = ISR_REASON_CHANGE;
			break;
		case 1:
			intReason = ISR_REASON_DISPLAY;
			break;
		case 2:
			intReason = ISR_REASON_CURSOR;
			break;
		default:
			serviced = FALSE;
			ERR("Unknown Interrupt Reason MessageNumber%d\n", MessageNumber);
		}
	} else {
		UNREFERENCED_PARAMETER(MessageNumber);
		UCHAR isrstat = virtio_read_isr_status(&m_VioDev);

		switch (isrstat) {
		case 1:
			intReason = (ISR_REASON_DISPLAY | ISR_REASON_CURSOR);
			break;
		case 3:
			intReason = ISR_REASON_CHANGE;
			break;
		default:
			serviced = FALSE;
			ERR("Unknown Interrupt Reason MessageNumber%d\n", isrstat);
		}
	}

	if (serviced) {
		InterlockedOr((PLONG)&m_PendingWorks, intReason);
		WdfInterruptQueueDpcForIsr(pDevcieContext->WdfInterrupt);
	}

	return serviced;
}

void VioGpuAdapterLite::ThreadWork(_In_ PVOID Context)
{
	TRACING();
	VioGpuAdapterLite *pdev = reinterpret_cast<VioGpuAdapterLite *>(Context);
	pdev->ThreadWorkRoutine();
}

void VioGpuAdapterLite::ThreadWorkRoutine(void)
{
	TRACING();
	NTSTATUS status = STATUS_SUCCESS;

	KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

	for (;;) {
		status = KeWaitForSingleObject(&m_ConfigUpdateEvent, Executive, KernelMode, FALSE, NULL);
		if (!NT_SUCCESS(status)) {
			ERR("Thread has not completed the wait successfully\n");
		}
		if (m_bStopWorkThread) {
			PsTerminateSystemThread(STATUS_SUCCESS);
		}
		ConfigChanged();
	}
}

void VioGpuAdapterLite::ConfigChanged(void)
{
	TRACING();
	NTSTATUS status = STATUS_SUCCESS;
	UINT32 events_read, events_clear = 0;
	virtio_get_config(&m_VioDev, FIELD_OFFSET(GPU_CONFIG, events_read), &events_read, sizeof(m_u32NumScanouts));
	if (events_read & VIRTIO_GPU_EVENT_DISPLAY) {
		status = GetModeList(&DisplayInfo);
		if (!NT_SUCCESS(status)) {
			ERR("GetModeList failed with %x\n", status);
			VioGpuDbgBreak();
		}
		if (hpd_event) {
			DBGPRINT("Sending Hot Plug event to UMD\n");
			KeSetEvent(hpd_event, IO_NO_INCREMENT, FALSE);
		}
		events_clear |= VIRTIO_GPU_EVENT_DISPLAY;
		virtio_set_config(&m_VioDev, FIELD_OFFSET(GPU_CONFIG, events_clear), &events_clear, sizeof(m_u32NumScanouts));
	}
}

VOID VioGpuAdapterLite::DpcRoutine(void)
{
	TRACING();
	PGPU_VBUFFER pvbuf = NULL;
	UINT len = 0;
	ULONG reason;
	while ((reason = InterlockedExchange((PLONG)&m_PendingWorks, 0)) != 0) {
		if ((reason & ISR_REASON_DISPLAY)) {
			while ((pvbuf = m_CtrlQueue.DequeueBuffer(&len)) != NULL) {
				DBGPRINT("m_CtrlQueue pvbuf = %p len = %d\n", pvbuf, len);
				PGPU_CTRL_HDR pcmd = (PGPU_CTRL_HDR)pvbuf->buf;
				PGPU_CTRL_HDR resp = (PGPU_CTRL_HDR)pvbuf->resp_buf;
				PKEVENT evnt = pvbuf->event;
				if (evnt == NULL) {
					if (resp->type != VIRTIO_GPU_RESP_OK_NODATA) {
						DBGPRINT("type = %xlu flags = %lu fence_id = %llu ctx_id = %lu cmd_type = %lu\n", resp->type,
								 resp->flags, resp->fence_id, resp->ctx_id, pcmd->type);
					}
					m_CtrlQueue.ReleaseBuffer(pvbuf);
					continue;
				}
				switch (pcmd->type) {
				case VIRTIO_GPU_CMD_RESOURCE_FLUSH: {
					UINT64 screenId = pcmd->fence_id;
					if (screenId >= m_u32NumScanouts) {
						ERR("DpcRoutine: fence_id %llu out of range\n", screenId);
						KeSetEvent(evnt, IO_NO_INCREMENT, FALSE);
						break;
					}
					if (m_screen[screenId].m_FlushCount > 0) {
						m_screen[screenId].m_FlushCount--;
						DBGPRINT("Screen id = %lld, m_FlushCount = %d\n", screenId, m_screen[screenId].m_FlushCount);
					} else {
						ERR("Screen is %lld, Flush Count is %d\n", screenId, m_screen[screenId].m_FlushCount);
					}
					ASSERT(evnt);
					KeSetEvent(evnt, IO_NO_INCREMENT, FALSE);
					break;
				}
				case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
				case VIRTIO_GPU_CMD_GET_EDID: {
					ASSERT(evnt);
					KeSetEvent(evnt, IO_NO_INCREMENT, FALSE);
				} break;
				default:
					ERR("Unknown cmd type 0x%x\n", resp->type);
					break;
				}
			}
		}
		if ((reason & ISR_REASON_CURSOR)) {
			while ((pvbuf = m_CursorQueue.DequeueCursor(&len)) != NULL) {
				DBGPRINT("m_CursorQueue pvbuf = %p len = %u\n", pvbuf, len);
				m_CursorQueue.ReleaseBuffer(pvbuf);
			};
		}
		if (reason & ISR_REASON_CHANGE) {
			DBGPRINT("ConfigChanged\n");
			KeSetEvent(&m_ConfigUpdateEvent, IO_NO_INCREMENT, FALSE);
		}
	}
}

VOID VioGpuAdapterLite::ResetDevice(VOID) { TRACING(); }

UINT ColorFormat(UINT format)
{
	TRACING();
	switch (format) {
	case D3DDDIFMT_A8R8G8B8:
		return VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
	case D3DDDIFMT_X8R8G8B8:
		return VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
	case D3DDDIFMT_A8B8G8R8:
		return VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM;
	case D3DDDIFMT_X8B8G8R8:
		return VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM;
	}
	ERR("Unsupported color format %d\n", format);
	return VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
}

void VioGpuAdapterLite::DestroyFrameBufferSlotObj(UINT32 screen_num, FrameBufSlot bufSlot, BOOLEAN bReset)
{
	TRACING();
	UINT index = m_screen[screen_num].GetFrameBufferIndex(bufSlot);
	DestroyFrameBufferObj(&m_screen[screen_num].m_pFrameBuf[index], bReset);
}

void VioGpuAdapterLite::DestroyFrameBufferObj(VioGpuObj **ppFbuf, BOOLEAN bReset)
{
	TRACING();
	UINT resid = 0;

	VioGpuObj *fbuf = (VioGpuObj *)InterlockedExchangePointer((PVOID volatile *)ppFbuf, NULL);
	if (fbuf == NULL)
		return;
	resid = (UINT)fbuf->GetId();
	m_CtrlQueue.InvalBacking(resid);
	m_CtrlQueue.UnrefResource(resid);
	if (bReset == TRUE) {
		m_CtrlQueue.SetScanout(0 /*FIXME m_Id*/, 0, 0, 0, 0, 0);
	}
	delete fbuf;
	m_Idr.PutId(resid);
}

void VioGpuAdapterLite::DestroyCursor(UINT32 screen_num)
{
	TRACING();

	VioGpuObj *cursor =
		(VioGpuObj *)InterlockedExchangePointer((PVOID volatile *)&m_screen[screen_num].m_pCursorBuf, NULL);

	if (cursor != NULL) {
		UINT id = (UINT)cursor->GetId();
		m_CtrlQueue.InvalBacking(id);
		m_CtrlQueue.UnrefResource(id);
		delete cursor;
		m_Idr.PutId(id);
	}
}

void VioGpuAdapterLite::DestroyFrameBufferCursorObjExt()
{
	TRACING();

	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {
		for (UINT32 j = 0; j < m_screen[i].FRAMEBUFFER_COUNT; j++) {
			DestroyFrameBufferObj(&m_screen[i].m_pFrameBuf[j], TRUE);
		}
		DestroyCursor(i);
	}
}

PAGED_CODE_SEG_BEGIN
void VioGpuAdapterLite::FlushFrameBufferObj(PVIDEO_MODE_INFORMATION pModeInfo, CURRENT_MODE *pCurrentMode)
{
	PAGED_CODE();
	TRACING();

	UINT targetId = pCurrentMode->DispInfo.TargetId;
	VioGpuObj *obj = m_screen[targetId].GetFrameBufferObj(FrameBufSlot::Front);
	if (obj == NULL) {
		ERR("FlushFrameBufferObj: no persistent framebuffer for screen %d\n", targetId);
		return;
	}
	UINT resid = (UINT)obj->GetId();

	// Blob (udmabuf) resources are read directly from the guest pages, so a
	// flush alone re-scans the updated content. Non-blob resources still need
	// the pixels re-uploaded first.
	if (!m_bBlobSupported) {
		m_CtrlQueue.TransferToHost2D(resid, 0, pModeInfo->VisScreenWidth, pModeInfo->VisScreenHeight, 0, 0, NULL);
	}

	m_screen[targetId].m_FlushCount++;
	m_CtrlQueue.ResFlush(resid, pModeInfo->VisScreenWidth, pModeInfo->VisScreenHeight, 0, 0, targetId,
						 &m_screen[targetId].m_FlushEvent);

	pCurrentMode->FrameBuffer.Ptr = obj->GetVirtualAddress();
	pCurrentMode->Flags.FrameBufferIsActive = TRUE;
}

void VioGpuAdapterLite::CreateFrameBufferObj(PVIDEO_MODE_INFORMATION pModeInfo, FrameBufSlot bufSlot,
											 CURRENT_MODE *pCurrentMode, WDFFILEOBJECT FileObject)
{
	UINT resid, format, size;
	VioGpuObj *obj;
	PAGED_CODE();
	TRACING();
	DBGPRINT("%d: %d, (%d x %d)\n", m_Id, pCurrentMode->DispInfo.TargetId, pModeInfo->VisScreenWidth,
			 pModeInfo->VisScreenHeight);
	ASSERT(m_screen[pCurrentMode->DispInfo.TargetId].GetFrameBufferObj(bufSlot) == NULL);
	size = pCurrentMode->DispInfo.Pitch * pModeInfo->VisScreenHeight;
	format = ColorFormat(pCurrentMode->DispInfo.ColorFormat);
	DBGPRINT("(%d -> %d)\n", pCurrentMode->DispInfo.ColorFormat, format);
	resid = m_Idr.GetId();

	if (!m_bBlobSupported) {
		m_CtrlQueue.CreateResource(resid, format, pModeInfo->VisScreenWidth, pModeInfo->VisScreenHeight);
	}

	// Update the frame segment based on the current mode
	if (pCurrentMode->FrameBuffer.Ptr) {
		if (m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.GetFbVAddr()) {
			m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.Close();
			m_screen[pCurrentMode->DispInfo.TargetId].m_LockOwner = NULL;
		}
		if (!m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.InitExt(size, pCurrentMode->FrameBuffer.Ptr)) {
			ERR("Failed to initialize external framebuffer segment\n");
			m_Idr.PutId(resid);
			return;
		}
		// Remember whose handle owns these locked pages so EvtFileCleanup can
		// unlock them if that handle closes without an explicit RELEASE_FB.
		m_screen[pCurrentMode->DispInfo.TargetId].m_LockOwner = FileObject;
	} else if (m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.GetFbVAddr() &&
			   size > m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.GetSize()) {
		m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.Close();
		m_screen[pCurrentMode->DispInfo.TargetId].m_LockOwner = NULL;
		m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment.Init(size, NULL);
	}

	obj = new (NonPagedPoolNx) VioGpuObj();
	if (obj == NULL) {
		ERR("Failed to allocate VioGpuObj\n");
		m_Idr.PutId(resid);
		return;
	}
	if (!obj->Init(size, &m_screen[pCurrentMode->DispInfo.TargetId].m_FrameSegment)) {
		ERR("Failed to init obj size = %d\n", size);
		delete obj;
		m_Idr.PutId(resid);
		return;
	}

	GpuObjectAttach(resid, obj, pModeInfo->VisScreenWidth, pModeInfo->VisScreenHeight, pCurrentMode->Stride);

	// Clear the new scanout backing before the first flush so the host doesn't
	// scan out the UMD's stale staging buffer for one frame during a mode change.

	if (obj->GetVirtualAddress()) {
		RtlZeroMemory(obj->GetVirtualAddress(), size);
	}

	if (m_bBlobSupported) {
		m_CtrlQueue.SetScanoutBlob(pCurrentMode->DispInfo.TargetId, resid, pModeInfo->VisScreenWidth,
								   pModeInfo->VisScreenHeight, format, 0, 0, pCurrentMode->Stride);
	} else {
		m_CtrlQueue.SetScanout(pCurrentMode->DispInfo.TargetId, resid, pModeInfo->VisScreenWidth,
							   pModeInfo->VisScreenHeight, 0, 0);
		// only required for non-blob
		m_CtrlQueue.TransferToHost2D(resid, 0, pModeInfo->VisScreenWidth, pModeInfo->VisScreenHeight, 0, 0, NULL);
	}
	m_screen[pCurrentMode->DispInfo.TargetId].m_FlushCount++;
	DBGPRINT("Screen num = %d, flushcount = %d\n", pCurrentMode->DispInfo.TargetId,
			 m_screen[pCurrentMode->DispInfo.TargetId].m_FlushCount);
	m_CtrlQueue.ResFlush(resid, pModeInfo->VisScreenWidth, pModeInfo->VisScreenHeight, 0, 0,
						 pCurrentMode->DispInfo.TargetId, &m_screen[pCurrentMode->DispInfo.TargetId].m_FlushEvent);
	m_screen[pCurrentMode->DispInfo.TargetId].SetFrameBufferObj(obj, bufSlot);
	pCurrentMode->FrameBuffer.Ptr = obj->GetVirtualAddress();
	pCurrentMode->Flags.FrameBufferIsActive = TRUE;
}

BOOLEAN VioGpuAdapterLite::CreateCursor(_In_ CONST POINTER_SHAPE *pSetPointerShape, _In_ CONST UINT cf)
{
	UINT resid, format, size;
	VioGpuObj *obj;
	PAGED_CODE();
	TRACING();
	ASSERT(m_screen[pSetPointerShape->pointer.VidPnSourceId].m_pCursorBuf == NULL);
	size = POINTER_SIZE * POINTER_SIZE * 4;
	format = ColorFormat(cf);
	resid = (UINT)m_Idr.GetId();

	if (!m_bBlobSupported) {
		m_CtrlQueue.CreateResource(resid, format, POINTER_SIZE, POINTER_SIZE);
	}

	if (!m_screen[pSetPointerShape->pointer.VidPnSourceId].m_CursorSegment.GetFbVAddr()) {
		m_screen[pSetPointerShape->pointer.VidPnSourceId].m_CursorSegment.Init(size, NULL);
	}

	obj = new (NonPagedPoolNx) VioGpuObj();
	if (!obj) {
		ERR("Failed to allocate VioGpuObj\n");
		return FALSE;
	}
	if (!obj->Init(size, &m_screen[pSetPointerShape->pointer.VidPnSourceId].m_CursorSegment)) {
		ERR("Failed to init obj size = %d\n", size);
		delete obj;
		return FALSE;
	}

	if (!GpuObjectAttach(resid, obj, POINTER_SIZE, POINTER_SIZE, POINTER_SIZE)) {
		ERR("Failed to attach gpu object\n");
		delete obj;
		return FALSE;
	}

	m_screen[pSetPointerShape->pointer.VidPnSourceId].m_pCursorBuf = obj;

	RECT Rect = {0};
	Rect.left = 0;
	Rect.top = 0;
	Rect.right = Rect.left + pSetPointerShape->pointer.Width;
	Rect.bottom = Rect.top + pSetPointerShape->pointer.Height;

	BLT_INFO DstBltInfo = {0};
	DstBltInfo.pBits = obj->GetVirtualAddress();
	DstBltInfo.Pitch = POINTER_SIZE * 4;
	DstBltInfo.PixelFmt = D3DDDIFMT_A8B8G8R8;
	DstBltInfo.BitsPerPel = BPPFromPixelFormat(DstBltInfo.PixelFmt);
	DstBltInfo.Offset.x = 0;
	DstBltInfo.Offset.y = 0;
	DstBltInfo.Rotation = D3DKMDT_VPPR_IDENTITY;
	DstBltInfo.Width = POINTER_SIZE;
	DstBltInfo.Height = POINTER_SIZE;
	RtlFillMemory(DstBltInfo.pBits, DstBltInfo.Pitch * DstBltInfo.Height, 0x00);

	BLT_INFO SrcBltInfo = {0};
	SrcBltInfo.pBits = (PVOID)pSetPointerShape->pointer.pPixels;
	SrcBltInfo.Pitch = pSetPointerShape->pointer.Pitch;
	SrcBltInfo.PixelFmt = D3DDDIFMT_A8R8G8B8;
	SrcBltInfo.BitsPerPel = BPPFromPixelFormat(SrcBltInfo.PixelFmt);

	SrcBltInfo.Offset.x = 0;
	SrcBltInfo.Offset.y = 0;
	SrcBltInfo.Rotation = D3DKMDT_VPPR_IDENTITY;
	SrcBltInfo.Width = pSetPointerShape->pointer.Width;
	SrcBltInfo.Height = pSetPointerShape->pointer.Height;

	BltBits(&DstBltInfo, &SrcBltInfo, 1, &Rect);

	if (!m_bBlobSupported) {
		// only required for non-blob
		m_CtrlQueue.TransferToHost2D(resid, 0, pSetPointerShape->pointer.Width, pSetPointerShape->pointer.Height, 0, 0,
									 NULL);
	}

	return TRUE;
}

BOOLEAN VioGpuAdapterLite::GpuObjectAttach(UINT res_id, VioGpuObj *obj, ULONGLONG width, ULONGLONG height,
										   ULONGLONG stride)
{
	PAGED_CODE();
	TRACING();
	PGPU_MEM_ENTRY ents = NULL;
	PSCATTER_GATHER_LIST sgl = NULL;
	UINT size = 0;
	sgl = obj->GetSGList();
	size = sizeof(GPU_MEM_ENTRY) * sgl->NumberOfElements;
	ents = reinterpret_cast<PGPU_MEM_ENTRY>(new (NonPagedPoolNx) BYTE[size]);

	if (!ents) {
		ERR("cannot allocate memory %x bytes numberofentries = %d\n", size, sgl->NumberOfElements);
		return FALSE;
	}
	// FIXME
	RtlZeroMemory(ents, size);

	for (UINT i = 0; i < sgl->NumberOfElements; i++) {
		ents[i].addr = sgl->Elements[i].Address.QuadPart;
		ents[i].length = sgl->Elements[i].Length;
		ents[i].padding = 0;
	}

	if (m_bBlobSupported) {
		m_CtrlQueue.CreateResourceBlob(res_id, ents, sgl->NumberOfElements, width, height, stride);
	} else {
		m_CtrlQueue.AttachBacking(res_id, ents, sgl->NumberOfElements);
	}

	obj->SetId(res_id);
	return TRUE;
}

VOID VioGpuAdapterLite::SetEvent(HANDLE event)
{
	TRACING();

	if (!event)
		return;

	PKEVENT newEvent = NULL;
	NTSTATUS status = ObReferenceObjectByHandle(event, SYNCHRONIZE | EVENT_MODIFY_STATE, *ExEventObjectType, UserMode,
												(PVOID *)&newEvent, NULL);
	if (!NT_SUCCESS(status)) {
		ERR("Couldn't retrieve event from handle. Error is %x\n", status);
		return;
	}

	/* Atomically store only if not already set; drop the extra reference if we lost the race */
	PKEVENT prev = (PKEVENT)InterlockedCompareExchangePointer((PVOID *)&hpd_event, newEvent, NULL);
	if (prev != NULL) {
		ObDereferenceObject(newEvent);
	}
}

VOID VioGpuAdapterLite::FillPresentStatus(struct hp_info *info)
{
	TRACING();
	for (UINT32 i = 0; i < m_u32NumScanouts; i++) {
		info->screen_present[i] = m_screen[i].enabled;
	}
}

PAGED_CODE_SEG_END

// Called from EvtInterruptDisable at DIRQL, so this must stay out of the PAGE
// code section: touching paged-out code above APC_LEVEL bugchecks with 0xD1.
void VioGpuAdapterLite::DisableInterruptExt()
{
	TRACING();
	m_CtrlQueue.DisableInterrupt();
	m_CursorQueue.DisableInterrupt();
}
