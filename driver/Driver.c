/*
 * Driver.c — RingSeal.sys 最小可编译骨架。
 *
 * 当前阶段（issue #1）只做「能编译」：注册空操作表的 minifilter +
 * 卸载回调。规则匹配/问用户态服务/日志/WFP callout 是后续功能单。
 *
 * 内核态铁律：禁 CRT、禁浮点；每条错误分支必须有清理。
 */

#include <fltKernel.h>

#define RS_KERNEL 1
#include "RsProto.h"

/* 池标签（ExAllocatePool2 用，后续功能单起用）：'lSRn' */
#define RS_TAG 'nSRl'

/* 跨 DriverEntry/卸载回调共享的 filter 句柄（minispy 同形） */
static PFLT_FILTER g_RsFilter = NULL;

DRIVER_INITIALIZE DriverEntry;

/* alloc_text 的 pragma 列表要求先声明后引用（C2157）——
 * 卸载回调的函数原型在此前向声明，定义见下。 */
NTSTATUS
RsFilterUnload (
    _In_ FLT_FILTER_UNLOAD_FLAGS Flags
    );

#ifdef ALLOC_PRAGMA
    #pragma alloc_text(INIT, DriverEntry)
    #pragma alloc_text(PAGE, RsFilterUnload)
#endif

/* ------------------------------------------------------------------ */
/* 空操作表：v1 骨架不挂任何 IRP 回调，唯一表项即 IRP_MJ_OPERATION_END。 */
/* 后续功能单在此追加 IRP_MJ_CREATE/WRITE 等的 pre/post 回调。          */
/* ------------------------------------------------------------------ */
CONST FLT_OPERATION_REGISTRATION RsCallbacks[] = {
    { IRP_MJ_OPERATION_END }
};

/* ------------------------------------------------------------------ */
/* 卸载回调：解注册 filter（骨架阶段唯一的已注册对象）。                  */
/* ------------------------------------------------------------------ */
NTSTATUS
RsFilterUnload (
    _In_ FLT_FILTER_UNLOAD_FLAGS Flags
    )
{
    UNREFERENCED_PARAMETER(Flags);

    /* minispy 同形：卸载回调直接解注册（句柄此时必非 NULL——
     * 只在 FltStartFiltering 成功后驱动才可卸载）。 */
    FltUnregisterFilter(g_RsFilter);
    g_RsFilter = NULL;
    return STATUS_SUCCESS;
}

CONST FLT_REGISTRATION RsFilterRegistration = {
    sizeof(FLT_REGISTRATION),   //  Size
    FLT_REGISTRATION_VERSION,   //  Version
    0,                          //  Flags
    NULL,                       //  Context
    RsCallbacks,                //  Operation callbacks
    RsFilterUnload,             //  FilterUnload
    NULL,                       //  InstanceSetup
    NULL,                       //  InstanceQueryTeardown
    NULL,                       //  InstanceTeardownStart
    NULL,                       //  InstanceTeardownComplete
    NULL,                       //  GenerateFileName
    NULL,                       //  GenerateDestinationFileName
    NULL                        //  NormalizeNameComponent
};

/* ------------------------------------------------------------------ */
/* DriverEntry：注册 minifilter 并启动过滤。                            */
/* 错误分支清理：注册成功后任何失败都必须 FltUnregisterFilter，          */
/* 否则驱动处于半初始化状态（minispy 同形）。                            */
/* ------------------------------------------------------------------ */
NTSTATUS
DriverEntry (
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    NTSTATUS status;

    UNREFERENCED_PARAMETER(RegistryPath);

    status = FltRegisterFilter(DriverObject,
                               &RsFilterRegistration,
                               &g_RsFilter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = FltStartFiltering(g_RsFilter);
    if (!NT_SUCCESS(status)) {
        FltUnregisterFilter(g_RsFilter);
        g_RsFilter = NULL;
        return status;
    }

    return STATUS_SUCCESS;
}
