// Compiled as C with the COM C-interface so we can read exact vtable slot numbers from the SDK headers.
#define CINTERFACE
#define COBJMACROS
#include <d3d12.h>
#include <stddef.h>
#define SLOT(T, M) ((int)(offsetof(T, M) / sizeof(void*)))
int slot_Device_CreateCommittedResource(void)  { return SLOT(ID3D12DeviceVtbl, CreateCommittedResource); }
int slot_Device_CreatePlacedResource(void)     { return SLOT(ID3D12DeviceVtbl, CreatePlacedResource); }
int slot_Device4_CreateCommittedResource1(void){ return SLOT(ID3D12Device4Vtbl, CreateCommittedResource1); }
#ifdef __ID3D12Device8_INTERFACE_DEFINED__
int slot_Device8_CreateCommittedResource2(void){ return SLOT(ID3D12Device8Vtbl, CreateCommittedResource2); }
int slot_Device8_CreatePlacedResource1(void)   { return SLOT(ID3D12Device8Vtbl, CreatePlacedResource1); }
#else
int slot_Device8_CreateCommittedResource2(void){ return -1; }
int slot_Device8_CreatePlacedResource1(void)   { return -1; }
#endif
