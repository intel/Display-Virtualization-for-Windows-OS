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

#pragma once

#include "edid.h"
#include "viogpu.h"
#include "helper.h"

extern "C" {
#include "..\EDIDParser\edidshared.h"
}
#pragma pack(push)
#pragma pack(1)

typedef struct
{
	UINT DriverStarted : 1;
	UINT HardwareInit : 1;
	UINT PointerEnabled : 1;
	UINT VgaDevice : 1;
	UINT Unused : 28;
} DEVICE_STATUS_FLAG;

#pragma pack(pop)

typedef struct _CURRENT_MODE
{
	DXGK_DISPLAY_INFORMATION DispInfo;
	D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;
	D3DKMDT_VIDPN_PRESENT_PATH_SCALING Scaling;
	UINT SrcModeWidth;
	UINT SrcModeHeight;
	UINT Stride;
	struct _CURRENT_MODE_FLAGS
	{
		UINT SourceNotVisible : 1;
		UINT FullscreenPresent : 1;
		UINT FrameBufferIsActive : 1;
		UINT DoNotMapOrUnmap : 1;
		UINT IsInternal : 1;
		UINT Unused : 27;
	} Flags;

	// Set when this CURRENT_MODE originates from an IOCTL_INTELVIRTDISPLAY_SET_MODE
	// rather than a steady-state frame present. A SET_MODE means the UMD has
	// rebuilt its staging buffer (including after a swapchain restart), so any
	// outstanding flush back-pressure from the previous swapchain is stale.
	BOOLEAN SetMode;

	PHYSICAL_ADDRESS ZeroedOutStart;
	PHYSICAL_ADDRESS ZeroedOutEnd;

	union
	{
		VOID *Ptr;
		ULONG64 Force8Bytes;
	} FrameBuffer;
} CURRENT_MODE;

typedef struct _POINTER_SHAPE
{
	UINT X;
	UINT Y;
	DXGKARG_SETPOINTERSHAPE pointer;
} POINTER_SHAPE;

enum class FrameBufSlot : UINT
{
	Front = 0,
	Back = 1,
};

// Number of consecutive frames that may be dropped due to an outstanding flush
// before the KMD assumes the host completion was lost and force-recovers. At
// ~60fps this is roughly a second of frozen output, long enough to never trip
// during normal back-pressure but short enough to be imperceptible on recovery.
#define FLUSH_STALL_LIMIT 60

class ScreenInfo
{
public:
	static constexpr size_t FRAMEBUFFER_COUNT = 2;
	PVIDEO_MODE_INFORMATION m_ModeInfo;
	ULONG m_ModeCount;
	PUSHORT m_ModeNumbers;
	USHORT m_CurrentMode;
	USHORT m_CustomMode;
	BYTE m_EDIDs[EDID_V1_BLOCK_SIZE];
	GPU_DISP_MODE_EXT gpu_disp_mode_ext[MAX_MODELIST_SIZE];
	output_modelist mode_list;
	KEVENT m_DisplayInfoEvent;
	KEVENT m_EdidEvent;
	KEVENT m_FlushEvent;
	VioGpuMemSegment m_FrameSegment;
	// important must be alligned to because of InterlockedExchangePointer usage
	VioGpuObj *m_pFrameBuf[FRAMEBUFFER_COUNT];
	// Guest backing pointer the persistent Front resource was built from;
	// used to detect when the scanout resource must be recreated.
	PVOID m_FbSrcAddr;
	// Dimensions the persistent Front resource was built for; a resolution
	// change must force a recreate even when m_FbSrcAddr is unchanged.
	UINT m_FbWidth;
	UINT m_FbHeight;
	// Stride/pitch the persistent Front resource and scanout-blob were configured
	// with; a change requires recreate to avoid host reading with stale layout.
	UINT m_FbStride;
	VioGpuObj *m_pCursorBuf;
	VioGpuMemSegment m_CursorSegment;
	// File object whose IOCTL caused m_FrameSegment to lock user-mode pages.
	// Lets EvtFileCleanup release the segment if that handle closes without
	// ever sending IOCTL_INTELVIRTDISPLAY_RELEASE_FB (e.g. the owning process
	// is force-terminated), so locked pages never outlive their process.
	WDFFILEOBJECT m_LockOwner;
	BOOL m_FlushCount;
	// Number of consecutive frames dropped because m_FlushCount stayed non-zero.
	// Guards against a lost/dropped flush completion wedging the screen forever.
	UINT m_FlushStallCount;
	BOOL enabled;
	KMUTEX m_segmentMutex;

public:
	ScreenInfo();
	~ScreenInfo();
	PVIDEO_MODE_INFORMATION GetModeInfo(UINT idx) { return &m_ModeInfo[idx]; }
	ULONG GetModeCount(void) { return m_ModeCount; }
	USHORT GetModeNumber(USHORT idx) { return m_ModeNumbers[idx]; }
	USHORT GetCurrentModeIndex(void) { return m_CurrentMode; }
	VioGpuObj *GetFrameBufferObj(FrameBufSlot buf);
	UINT GetFrameBufferIndex(FrameBufSlot bufSlot);
	void SetFrameBufferObj(VioGpuObj *buf, FrameBufSlot bufType);
	void SwapFramebuffer();
	void SetCurrentModeIndex(USHORT idx) { m_CurrentMode = idx; }
	void SetCustomDisplay(_In_ USHORT xres, _In_ USHORT yres);
	void SetVideoModeInfo(UINT Idx, PGPU_DISP_MODE_EXT pModeInfo);
	void Reset();

private:
	UINT m_FrontBufferIndex;
};

class IVioGpuAdapterLite
{
public:
	IVioGpuAdapterLite(_In_ PVOID pvDevcieContext)
	{
		m_pvDeviceContext = pvDevcieContext;
		m_bEDID = FALSE;
		m_Id = 0;
		RtlZeroMemory(&m_screen_mutex, sizeof(m_screen_mutex));
	}
	virtual ~IVioGpuAdapterLite(void) { ; }
	virtual NTSTATUS SetPowerState(DEVICE_POWER_STATE DevicePowerState) = 0;
	virtual NTSTATUS HWInit(WDFCMRESLIST pResList, DXGK_DISPLAY_INFORMATION *pDispInfo) = 0;
	virtual NTSTATUS HWClose(void) = 0;
	virtual BOOLEAN InterruptRoutine(_In_ ULONG MessageNumber) = 0;
	virtual VOID DpcRoutine(void) = 0;
	virtual VOID ResetDevice(void) = 0;
	virtual VOID BlackOutScreen(CURRENT_MODE *pCurrentMod) = 0;
	virtual NTSTATUS SetPointerShape(_In_ CONST POINTER_SHAPE *pSetPointerShape, _In_ CONST UINT cf,
									 _In_ CONST UINT cv) = 0;
	virtual NTSTATUS SetPointerPosition(_In_ CONST DXGKARG_SETPOINTERPOSITION *pSetPointerPosition) = 0;
	ULONG GetInstanceId(void) { return m_Id; }
	PVOID GetVioGpu(void) { return m_pvDeviceContext; }
	virtual PBYTE GetEdidData(UINT Idx) = 0;
	virtual PHYSICAL_ADDRESS GetFrameBufferPA(void) = 0;
	DXGK_DISPLAY_INFORMATION DisplayInfo = {1024, 768, 4096, D3DDDIFMT_X8R8G8B8, 0, 0, 0};

protected:
	virtual NTSTATUS GetModeList(DXGK_DISPLAY_INFORMATION *pDispInfo) = 0;

protected:
	ULONG m_Id;
	ScreenInfo m_screen[MAX_SCAN_OUT];
	BOOLEAN m_bEDID;
	KMUTEX m_screen_mutex;

public:
	PVOID m_pvDeviceContext;
};

class VioGpuAdapterLite : public IVioGpuAdapterLite
{
public:
	VioGpuAdapterLite(_In_ PVOID pvDeviceContext);
	~VioGpuAdapterLite(void);
	NTSTATUS SetCurrentModeExt(CURRENT_MODE *pCurrentMode, _In_opt_ WDFFILEOBJECT FileObject = NULL);
	// Tear down the persistent scanout resource for a screen. Called when the
	// UMD is about to unmap the staging buffer those guest pages belong to.
	NTSTATUS ReleaseFrameBuffer(UINT32 screen_num);
	// Releases any screen whose frame segment was locked on behalf of FileObject.
	// Called from EvtFileCleanup so a handle close always unlocks its pages.
	VOID ReleaseFrameBuffersForFileObject(_In_ WDFFILEOBJECT FileObject);
	NTSTATUS SetPowerState(DEVICE_POWER_STATE DevicePowerState);
	NTSTATUS HWInit(WDFCMRESLIST pResList, DXGK_DISPLAY_INFORMATION *pDispInfo);
	NTSTATUS HWClose(void);
	NTSTATUS ExecutePresentDisplayZeroCopy(_In_ BYTE *SrcAddr, _In_ UINT SrcBytesPerPixel, _In_ LONG SrcPitch,
										   _In_ UINT SrcWidth, _In_ UINT SrcHeight, _In_ UINT ScreenNum,
										   _In_ UINT Stride, _In_opt_ WDFFILEOBJECT FileObject = NULL);
	VOID BlackOutScreen(CURRENT_MODE *pCurrentMod);
	BOOLEAN InterruptRoutine(_In_ ULONG MessageNumber);
	VOID DpcRoutine(void);
	VOID ResetDevice(VOID);
	NTSTATUS SetPointerShape(_In_ CONST POINTER_SHAPE *pSetPointerShape, _In_ CONST UINT cf, _In_ CONST UINT cv);
	NTSTATUS SetPointerPosition(_In_ CONST DXGKARG_SETPOINTERPOSITION *pSetPointerPosition);
	CPciResources *GetPciResources(void) { return &m_PciResources; }
	BOOLEAN IsMSIEnabled() { return m_PciResources.IsMSIEnabled(); }
	PHYSICAL_ADDRESS GetFrameBufferPA(void) { return m_PciResources.GetPciBar(0)->GetPA(); }
	NTSTATUS IoDeviceControl();
	BOOLEAN IsHardwareInit() const { return m_Flags.HardwareInit; }
	UINT32 GetNumScreens() { return m_u32NumScanouts; }
	UINT32 GetModeListSize(UINT32 screen_num) { return m_screen[screen_num].mode_list.modelist_size; }
	VOID CopyResolution(UINT32 screen_num, struct edid_info *edata);
	PVOID GetFbVAddr(UINT32 screen_num) { return m_screen[screen_num].m_FrameSegment.GetFbVAddr(); }
	VOID Close(UINT32 screen_num) { m_screen[screen_num].m_FrameSegment.Close(); }
	PBYTE GetEdidData(UINT Idx);
	VOID FillPresentStatus(struct hp_info *info);
	VOID SetEvent(HANDLE event);
	void DestroyFrameBufferCursorObjExt();
	void DisableInterruptExt();

private:
	void SetHardwareInit(BOOLEAN init) { m_Flags.HardwareInit = init; }
	NTSTATUS VioGpuAdapterLiteInit();
	void VioGpuAdapterLiteClose(void);
	NTSTATUS GetModeList(DXGK_DISPLAY_INFORMATION *pDispInfo);
	BOOLEAN AckFeature(UINT64 Feature);
	BOOLEAN GetDisplayInfo(UINT32 screen_num);
	void ProcessEdid(UINT32 screen_num);
	BOOLEAN GetEdids(UINT32 screen_num);
	void AddEdidModes(UINT32 screen_num);
	void CreateFrameBufferObj(PVIDEO_MODE_INFORMATION pModeInfo, FrameBufSlot bufType, CURRENT_MODE *pCurrentMode,
							  _In_opt_ WDFFILEOBJECT FileObject);
	void FlushFrameBufferObj(PVIDEO_MODE_INFORMATION pModeInfo, CURRENT_MODE *pCurrentMode);
	void DestroyFrameBufferSlotObj(UINT32 screen_num, FrameBufSlot bufSlot, BOOLEAN bReset);
	void DestroyFrameBufferObj(VioGpuObj **ppFbuf, BOOLEAN bReset);
	BOOLEAN CreateCursor(_In_ CONST POINTER_SHAPE *pSetPointerShape, _In_ CONST UINT cf);
	void DestroyCursor(UINT32 screen_num);
	BOOLEAN GpuObjectAttach(UINT res_id, VioGpuObj *obj, ULONGLONG width, ULONGLONG height, ULONGLONG stride);
	void static ThreadWork(_In_ PVOID Context);
	void ThreadWorkRoutine(void);
	void ConfigChanged(void);
	NTSTATUS VirtIoDeviceInit(void);
	DEVICE_STATUS_FLAG m_Flags;
	VirtIODevice m_VioDev;
	CPciResources m_PciResources;
	UINT64 m_u64HostFeatures;
	UINT64 m_u64GuestFeatures;
	UINT32 m_u32NumCapsets;
	UINT32 m_u32NumScanouts;
	CtrlQueue m_CtrlQueue;
	CrsrQueue m_CursorQueue;
	VioGpuBuf m_GpuBuf;
	VioGpuIdr m_Idr;
	volatile ULONG m_PendingWorks;
	KEVENT m_ConfigUpdateEvent;
	PETHREAD m_pWorkThread;
	BOOLEAN m_bStopWorkThread;
	CURRENT_MODE m_CurrentModeInfo;
	BOOLEAN m_bBlobSupported;
	PKEVENT hpd_event;
};
