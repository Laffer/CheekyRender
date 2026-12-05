option casemap:none

EXTERN xrfb_ensure_real_dxgi:PROC

EXTERN g_real_ApplyCompatResolutionQuirking:QWORD
EXTERN g_real_CompatString:QWORD
EXTERN g_real_CompatValue:QWORD
EXTERN g_real_DXGID3D10CreateDevice:QWORD
EXTERN g_real_DXGID3D10CreateLayeredDevice:QWORD
EXTERN g_real_DXGID3D10GetLayeredDeviceSize:QWORD
EXTERN g_real_DXGID3D10RegisterLayers:QWORD
EXTERN g_real_DXGIDeclareAdapterRemovalSupport:QWORD
EXTERN g_real_DXGIDisableVBlankVirtualization:QWORD
EXTERN g_real_DXGIDumpJournal:QWORD
EXTERN g_real_DXGIGetDebugInterface1:QWORD
EXTERN g_real_DXGIReportAdapterConfiguration:QWORD
EXTERN g_real_PIXBeginCapture:QWORD
EXTERN g_real_PIXEndCapture:QWORD
EXTERN g_real_PIXGetCaptureState:QWORD
EXTERN g_real_UpdateHMDEmulationStatus:QWORD

; Preserve all register arguments while resolving the system DXGI module.
; Stack arguments remain at their original addresses and are untouched.
FORWARD_EXPORT MACRO public_name:req, target_slot:req, export_id:req
    public public_name
    public_name PROC
        cmp qword ptr [target_slot], 0
        jne forward_ready

        sub rsp, 088h
        mov qword ptr [rsp + 020h], rcx
        mov qword ptr [rsp + 028h], rdx
        mov qword ptr [rsp + 030h], r8
        mov qword ptr [rsp + 038h], r9
        movdqu xmmword ptr [rsp + 040h], xmm0
        movdqu xmmword ptr [rsp + 050h], xmm1
        movdqu xmmword ptr [rsp + 060h], xmm2
        movdqu xmmword ptr [rsp + 070h], xmm3
        mov ecx, export_id
        call xrfb_ensure_real_dxgi
        movdqu xmm0, xmmword ptr [rsp + 040h]
        movdqu xmm1, xmmword ptr [rsp + 050h]
        movdqu xmm2, xmmword ptr [rsp + 060h]
        movdqu xmm3, xmmword ptr [rsp + 070h]
        mov rcx, qword ptr [rsp + 020h]
        mov rdx, qword ptr [rsp + 028h]
        mov r8, qword ptr [rsp + 030h]
        mov r9, qword ptr [rsp + 038h]
        add rsp, 088h

        cmp qword ptr [target_slot], 0
        jne forward_ready
        mov eax, 080004001h
        ret

    forward_ready:
        jmp qword ptr [target_slot]
    public_name ENDP
ENDM

.code

FORWARD_EXPORT xrfb_forward_ApplyCompatResolutionQuirking, g_real_ApplyCompatResolutionQuirking, 1
FORWARD_EXPORT xrfb_forward_CompatString, g_real_CompatString, 2
FORWARD_EXPORT xrfb_forward_CompatValue, g_real_CompatValue, 3
FORWARD_EXPORT xrfb_forward_DXGID3D10CreateDevice, g_real_DXGID3D10CreateDevice, 4
FORWARD_EXPORT xrfb_forward_DXGID3D10CreateLayeredDevice, g_real_DXGID3D10CreateLayeredDevice, 5
FORWARD_EXPORT xrfb_forward_DXGID3D10GetLayeredDeviceSize, g_real_DXGID3D10GetLayeredDeviceSize, 6
FORWARD_EXPORT xrfb_forward_DXGID3D10RegisterLayers, g_real_DXGID3D10RegisterLayers, 7
FORWARD_EXPORT xrfb_forward_DXGIDeclareAdapterRemovalSupport, g_real_DXGIDeclareAdapterRemovalSupport, 8
FORWARD_EXPORT xrfb_forward_DXGIDisableVBlankVirtualization, g_real_DXGIDisableVBlankVirtualization, 9
FORWARD_EXPORT xrfb_forward_DXGIDumpJournal, g_real_DXGIDumpJournal, 10
FORWARD_EXPORT xrfb_forward_DXGIGetDebugInterface1, g_real_DXGIGetDebugInterface1, 11
FORWARD_EXPORT xrfb_forward_DXGIReportAdapterConfiguration, g_real_DXGIReportAdapterConfiguration, 12
FORWARD_EXPORT xrfb_forward_PIXBeginCapture, g_real_PIXBeginCapture, 13
FORWARD_EXPORT xrfb_forward_PIXEndCapture, g_real_PIXEndCapture, 14
FORWARD_EXPORT xrfb_forward_PIXGetCaptureState, g_real_PIXGetCaptureState, 15
FORWARD_EXPORT xrfb_forward_UpdateHMDEmulationStatus, g_real_UpdateHMDEmulationStatus, 17

END
