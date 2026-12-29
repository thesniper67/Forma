#include "injector.hpp"

#include <TlHelp32.h>
#include <winternl.h>

#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace FormaUI
{
namespace
{
constexpr NTSTATUS kStatusInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);
constexpr NTSTATUS kStatusBufferOverflow = static_cast<NTSTATUS>(0x80000005L);

using NtAllocFn = NTSTATUS(NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
using NtWriteFn = NTSTATUS(NTAPI*)(HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);
using NtProtectFn = NTSTATUS(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG, PULONG);
using NtFreeFn = NTSTATUS(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
using NtQipFn = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtQoFn = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtSetIoFn = NTSTATUS(NTAPI*)(HANDLE, PVOID, PVOID, NTSTATUS, ULONG_PTR);
using NtOpenProcFn = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, PVOID, PVOID);
using NtReadFn = NTSTATUS(NTAPI*)(HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);

struct NtApi
{
    NtAllocFn alloc = nullptr;
    NtWriteFn write = nullptr;
    NtProtectFn protect = nullptr;
    NtFreeFn free = nullptr;
    NtQipFn qip = nullptr;
    NtQoFn qo = nullptr;
    NtSetIoFn set_io = nullptr;
    NtOpenProcFn open_process = nullptr;
    NtReadFn read = nullptr;
    bool ok = false;
};

const NtApi& Nt()
{
    static const NtApi api = []
    {
        NtApi a;
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll)
            return a;
        a.alloc = reinterpret_cast<NtAllocFn>(GetProcAddress(ntdll, "NtAllocateVirtualMemory"));
        a.write = reinterpret_cast<NtWriteFn>(GetProcAddress(ntdll, "NtWriteVirtualMemory"));
        a.protect = reinterpret_cast<NtProtectFn>(GetProcAddress(ntdll, "NtProtectVirtualMemory"));
        a.free = reinterpret_cast<NtFreeFn>(GetProcAddress(ntdll, "NtFreeVirtualMemory"));
        a.qip = reinterpret_cast<NtQipFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
        a.qo = reinterpret_cast<NtQoFn>(GetProcAddress(ntdll, "NtQueryObject"));
        a.set_io = reinterpret_cast<NtSetIoFn>(GetProcAddress(ntdll, "NtSetIoCompletion"));
        a.open_process = reinterpret_cast<NtOpenProcFn>(GetProcAddress(ntdll, "NtOpenProcess"));
        a.read = reinterpret_cast<NtReadFn>(GetProcAddress(ntdll, "NtReadVirtualMemory"));
        a.ok = a.alloc && a.write && a.protect && a.free && a.qip && a.qo && a.set_io && a.open_process && a.read;
        return a;
    }();
    return api;
}

HANDLE OpenProcessNt(DWORD pid, ACCESS_MASK access)
{
    const NtApi& nt = Nt();
    if (!nt.open_process)
        return nullptr;
    HANDLE process = nullptr;
    CLIENT_ID cid{};
    cid.UniqueProcess = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(pid));
    cid.UniqueThread = nullptr;
    OBJECT_ATTRIBUTES oa{};
    oa.Length = sizeof(oa);
    if (nt.open_process(&process, access, &oa, &cid) < 0)
        return nullptr;
    return process;
}

struct HandleEntry
{
    HANDLE handle;
    ULONG_PTR handle_count;
    ULONG_PTR pointer_count;
    ACCESS_MASK granted_access;
    ULONG object_type_index;
    ULONG handle_attributes;
    ULONG reserved;
};

struct HandleSnapshot
{
    ULONG_PTR count;
    HandleEntry entries[1];
};

struct ObjectTypeInfo
{
    UNICODE_STRING type_name;
};

bool EqualsNoCase(const wchar_t* a, const wchar_t* b)
{
    return _wcsicmp(a, b) == 0;
}

uintptr_t GetRemoteModuleBase(DWORD pid, const wchar_t* moduleName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    uintptr_t base = 0;
    if (Module32FirstW(snap, &entry))
    {
        do
        {
            if (EqualsNoCase(entry.szModule, moduleName))
            {
                base = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
                break;
            }
        } while (Module32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return base;
}

bool RvaToOffset(const std::vector<uint8_t>& data, uint32_t rva, uint32_t& outOffset)
{
    if (data.size() < 0x40)
        return false;
    const uint32_t peOffset = *reinterpret_cast<const uint32_t*>(data.data() + 0x3C);
    if (peOffset + 0x18 > data.size())
        return false;
    if (std::memcmp(data.data() + peOffset, "PE\0\0", 4) != 0)
        return false;

    const uint16_t sectionCount = *reinterpret_cast<const uint16_t*>(data.data() + peOffset + 6);
    const uint16_t optionalSize = *reinterpret_cast<const uint16_t*>(data.data() + peOffset + 20);
    const uint32_t sectionTable = peOffset + 24 + optionalSize;
    if (sectionTable + static_cast<uint32_t>(sectionCount) * 40 > data.size())
        return false;

    for (uint16_t i = 0; i < sectionCount; ++i)
    {
        const uint8_t* sec = data.data() + sectionTable + static_cast<uint32_t>(i) * 40;
        const uint32_t virtualSize = *reinterpret_cast<const uint32_t*>(sec + 8);
        const uint32_t virtualAddress = *reinterpret_cast<const uint32_t*>(sec + 12);
        const uint32_t rawSize = *reinterpret_cast<const uint32_t*>(sec + 16);
        const uint32_t rawPointer = *reinterpret_cast<const uint32_t*>(sec + 20);
        const uint32_t span = virtualSize ? virtualSize : rawSize;
        if (rva >= virtualAddress && rva < virtualAddress + span)
        {
            const uint32_t delta = rva - virtualAddress;
            if (delta >= rawSize)
                return false;
            outOffset = rawPointer + delta;
            return outOffset < data.size();
        }
    }
    return false;
}

bool FindExportRva(const std::wstring& dllPath, const char* exportName, uint32_t& outRva)
{
    std::ifstream in(dllPath, std::ios::binary);
    if (!in)
        return false;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.size() < 0x100 || data[0] != 'M' || data[1] != 'Z')
        return false;

    const uint32_t peOffset = *reinterpret_cast<const uint32_t*>(data.data() + 0x3C);
    if (peOffset + 0x18 > data.size())
        return false;
    const uint16_t magic = *reinterpret_cast<const uint16_t*>(data.data() + peOffset + 24);
    if (magic != 0x20B) // PE32+ (x64)
        return false;

    const uint32_t exportDirRva = *reinterpret_cast<const uint32_t*>(data.data() + peOffset + 24 + 112);
    const uint32_t exportDirSize = *reinterpret_cast<const uint32_t*>(data.data() + peOffset + 24 + 116);
    if (!exportDirRva || !exportDirSize)
        return false;

    uint32_t exportOffset = 0;
    if (!RvaToOffset(data, exportDirRva, exportOffset) || exportOffset + 40 > data.size())
        return false;

    const auto* dir = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(data.data() + exportOffset);
    uint32_t namesOffset = 0, ordinalsOffset = 0, functionsOffset = 0;
    if (!RvaToOffset(data, dir->AddressOfNames, namesOffset) ||
        !RvaToOffset(data, dir->AddressOfNameOrdinals, ordinalsOffset) ||
        !RvaToOffset(data, dir->AddressOfFunctions, functionsOffset))
        return false;

    for (DWORD i = 0; i < dir->NumberOfNames; ++i)
    {
        if (namesOffset + (i + 1) * sizeof(uint32_t) > data.size() ||
            ordinalsOffset + (i + 1) * sizeof(uint16_t) > data.size())
            break;
        const uint32_t nameRva = *reinterpret_cast<const uint32_t*>(data.data() + namesOffset + i * sizeof(uint32_t));
        uint32_t nameOffset = 0;
        if (!RvaToOffset(data, nameRva, nameOffset))
            continue;
        if (nameOffset >= data.size())
            continue;
        const char* name = reinterpret_cast<const char*>(data.data() + nameOffset);
        const size_t maxLen = data.size() - nameOffset;
        if (std::strncmp(name, exportName, maxLen) != 0)
            continue;

        const uint16_t ordinal = *reinterpret_cast<const uint16_t*>(data.data() + ordinalsOffset + i * sizeof(uint16_t));
        if (functionsOffset + (static_cast<uint32_t>(ordinal) + 1) * sizeof(uint32_t) > data.size())
            return false;
        outRva = *reinterpret_cast<const uint32_t*>(data.data() + functionsOffset + ordinal * sizeof(uint32_t));
        return outRva != 0;
    }
    return false;
}

bool QueryObjectType(HANDLE handle, std::vector<uint8_t>& buffer, ObjectTypeInfo*& out)
{
    const NtApi& nt = Nt();
    for (int attempt = 0; attempt < 4; attempt++)
    {
        ULONG returned = 0;
        NTSTATUS status = nt.qo(handle, 2, buffer.data(), static_cast<ULONG>(buffer.size()), &returned);
        if (status >= 0)
        {
            out = reinterpret_cast<ObjectTypeInfo*>(buffer.data());
            return true;
        }
        if (status != kStatusInfoLengthMismatch && status != kStatusBufferOverflow)
            return false;
        const SIZE_T next = returned ? returned + 0x1000 : buffer.size() * 2;
        if (next > 0x40000)
            return false;
        buffer.resize(next);
    }
    return false;
}

// Snapshot the target's handles and duplicate the first IoCompletion handle.
HANDLE FindCompletionHandle(HANDLE process)
{
    const NtApi& nt = Nt();
    std::vector<uint8_t> buffer(0x20000);
    ULONG returned = 0;
    NTSTATUS status = kStatusInfoLengthMismatch;

    for (int attempt = 0; attempt < 8 && status == kStatusInfoLengthMismatch; attempt++)
    {
        status = nt.qip(process, 51, buffer.data(), static_cast<ULONG>(buffer.size()), &returned);
        if (status == kStatusInfoLengthMismatch)
        {
            const SIZE_T next = returned ? returned + 0x1000 : buffer.size() * 2;
            if (next > 0x4000000)
                return nullptr;
            buffer.resize(next);
        }
    }

    if (status < 0)
        return nullptr;

    auto* snapshot = reinterpret_cast<HandleSnapshot*>(buffer.data());
    if (!snapshot->count || snapshot->count > 0x10000)
        return nullptr;

    std::vector<uint8_t> typeBuffer(0x4000);
    for (ULONG_PTR i = 0; i < snapshot->count; i++)
    {
        HANDLE duplicate = nullptr;
        if (!DuplicateHandle(process, snapshot->entries[i].handle, GetCurrentProcess(), &duplicate, 0, FALSE,
                             DUPLICATE_SAME_ACCESS))
            continue;

        ObjectTypeInfo* type = nullptr;
        if (QueryObjectType(duplicate, typeBuffer, type) && type->type_name.Buffer && type->type_name.Length > 0 &&
            wcscmp(type->type_name.Buffer, L"IoCompletion") == 0)
            return duplicate;

        CloseHandle(duplicate);
    }

    return nullptr;
}

bool RunInThreadPool(HANDLE process, PVOID function, PVOID* outBlock)
{
    if (outBlock)
        *outBlock = nullptr;

    const NtApi& nt = Nt();
    if (!nt.ok || !process || !function)
        return false;

    HANDLE completion = FindCompletionHandle(process);
    if (!completion)
        return false;

    PVOID block = nullptr;
    SIZE_T blockSize = 0x1000;
    if (nt.alloc(process, &block, 0, &blockSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) < 0 || !block)
    {
        CloseHandle(completion);
        return false;
    }

    struct TpDirect
    {
        PVOID callback;
    };
    TpDirect direct{ function };

    SIZE_T written = 0;
    if (nt.write(process, block, &direct, sizeof(direct), &written) < 0 || written != sizeof(direct))
    {
        nt.free(process, &block, &blockSize, MEM_RELEASE);
        CloseHandle(completion);
        return false;
    }

    const NTSTATUS status = nt.set_io(completion, block, nullptr, 0, 0);
    CloseHandle(completion);

    if (status < 0)
    {
        nt.free(process, &block, &blockSize, MEM_RELEASE);
        return false;
    }

    if (outBlock)
        *outBlock = block;
    return true;
}

// sub rsp, 0x28 / mov rcx, arg / mov rax, fn / call rax / mov rax, flag /
// mov dword ptr [rax], 1 / add rsp, 0x28 / ret
std::vector<uint8_t> MakeCallStub(uintptr_t argument, uintptr_t function, uintptr_t flag)
{
    std::vector<uint8_t> stub;
    stub.reserve(48);

    const uint8_t prologue[] = { 0x48, 0x83, 0xEC, 0x28 };
    stub.insert(stub.end(), std::begin(prologue), std::end(prologue));

    stub.push_back(0x48);
    stub.push_back(0xB9);
    const uint8_t* arg_bytes = reinterpret_cast<const uint8_t*>(&argument);
    stub.insert(stub.end(), arg_bytes, arg_bytes + sizeof(argument));

    stub.push_back(0x48);
    stub.push_back(0xB8);
    const uint8_t* fn_bytes = reinterpret_cast<const uint8_t*>(&function);
    stub.insert(stub.end(), fn_bytes, fn_bytes + sizeof(function));

    stub.push_back(0xFF);
    stub.push_back(0xD0);

    stub.push_back(0x48);
    stub.push_back(0xB8);
    const uint8_t* flag_bytes = reinterpret_cast<const uint8_t*>(&flag);
    stub.insert(stub.end(), flag_bytes, flag_bytes + sizeof(flag));

    const uint8_t store[] = { 0xC7, 0x00, 0x01, 0x00, 0x00, 0x00 };
    stub.insert(stub.end(), std::begin(store), std::end(store));

    const uint8_t epilogue[] = { 0x48, 0x83, 0xC4, 0x28, 0xC3 };
    stub.insert(stub.end(), std::begin(epilogue), std::end(epilogue));

    return stub;
}

bool QueueStub(HANDLE process, const std::vector<uint8_t>& stub, PVOID* outStub, PVOID* outBlock,
               std::wstring& error)
{
    const NtApi& nt = Nt();
    PVOID remoteStub = nullptr;
    SIZE_T stubSize = stub.size();

    if (nt.alloc(process, &remoteStub, 0, &stubSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) < 0 || !remoteStub)
    {
        error = L"NtAllocateVirtualMemory failed for stub";
        return false;
    }

    SIZE_T written = 0;
    if (nt.write(process, remoteStub, const_cast<uint8_t*>(stub.data()), stub.size(), &written) < 0 ||
        written != stub.size())
    {
        nt.free(process, &remoteStub, &stubSize, MEM_RELEASE);
        error = L"NtWriteVirtualMemory failed for stub";
        return false;
    }

    ULONG old = 0;
    if (nt.protect(process, &remoteStub, &stubSize, PAGE_EXECUTE_READ, &old) < 0)
    {
        nt.free(process, &remoteStub, &stubSize, MEM_RELEASE);
        error = L"NtProtectVirtualMemory failed for stub";
        return false;
    }

    if (!RunInThreadPool(process, remoteStub, outBlock))
    {
        nt.free(process, &remoteStub, &stubSize, MEM_RELEASE);
        error = L"thread pool dispatch failed";
        return false;
    }

    if (outStub)
        *outStub = remoteStub;
    return true;
}

bool WaitFlag(HANDLE process, uintptr_t flag, DWORD timeoutMs)
{
    const NtApi& nt = Nt();
    const uint64_t deadline = GetTickCount64() + timeoutMs;
    for (;;)
    {
        DWORD value = 0;
        SIZE_T read = 0;
        if (nt.read && nt.read(process, reinterpret_cast<PVOID>(flag), &value, sizeof(value), &read) >= 0 &&
            read == sizeof(value) && value != 0)
            return true;
        if (GetTickCount64() >= deadline)
            return false;
        Sleep(5);
    }
}

void WipeAndFree(HANDLE process, PVOID base, SIZE_T size)
{
    if (!base)
        return;
    const NtApi& nt = Nt();
    std::vector<uint8_t> zeros(size, 0);
    SIZE_T written = 0;
    nt.write(process, base, zeros.data(), zeros.size(), &written);
    PVOID address = base;
    SIZE_T region = size;
    nt.free(process, &address, &region, MEM_RELEASE);
}

bool WaitModule(HANDLE process, const wchar_t* moduleName, DWORD timeoutMs)
{
    const uint64_t deadline = GetTickCount64() + timeoutMs;
    for (;;)
    {
        if (GetRemoteModuleBase(GetProcessId(process), moduleName))
            return true;
        if (GetTickCount64() >= deadline)
            return false;
        Sleep(5);
    }
}
} // namespace

std::vector<DWORD> FindRobloxProcesses()
{
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return pids;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snap, &entry))
    {
        do
        {
            if (EqualsNoCase(entry.szExeFile, L"RobloxPlayerBeta.exe") && entry.th32ProcessID != GetCurrentProcessId())
                pids.push_back(entry.th32ProcessID);
        } while (Process32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return pids;
}

bool IsModuleLoaded(DWORD pid, const wchar_t* moduleName)
{
    return GetRemoteModuleBase(pid, moduleName) != 0;
}

InjectResult InjectModule(DWORD pid, const std::wstring& modulePath)
{
    InjectResult result;
    result.pid = pid;
    if (!pid)
    {
        result.message = L"No Roblox process selected";
        return result;
    }

    const NtApi& nt = Nt();
    if (!nt.ok)
    {
        result.message = L"ntdll entry points unavailable";
        return result;
    }

    const DWORD access = PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION |
                         PROCESS_DUP_HANDLE | SYNCHRONIZE;
    HANDLE process = OpenProcessNt(pid, access);
    if (!process)
    {
        result.message = L"NtOpenProcess failed (" + std::to_wstring(GetLastError()) + L")";
        return result;
    }

    uintptr_t moduleBase = GetRemoteModuleBase(pid, L"Module.dll");
    if (!moduleBase)
    {
        HMODULE localKernel32 = GetModuleHandleW(L"kernel32.dll");
        FARPROC localLoadLibrary = localKernel32 ? GetProcAddress(localKernel32, "LoadLibraryW") : nullptr;
        const uintptr_t remoteKernel32 = GetRemoteModuleBase(pid, L"kernel32.dll");
        const uintptr_t remoteLoadLibrary =
            (localKernel32 && localLoadLibrary && remoteKernel32)
                ? remoteKernel32 + (reinterpret_cast<uintptr_t>(localLoadLibrary) -
                                    reinterpret_cast<uintptr_t>(localKernel32))
                : 0;
        if (!remoteLoadLibrary)
        {
            result.message = L"LoadLibraryW not found in target";
            CloseHandle(process);
            return result;
        }

        const SIZE_T pathBytes = (modulePath.size() + 1) * sizeof(wchar_t);
        PVOID remotePath = nullptr;
        SIZE_T pathSize = pathBytes;
        if (nt.alloc(process, &remotePath, 0, &pathSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) < 0 || !remotePath)
        {
            result.message = L"NtAllocateVirtualMemory failed for path";
            CloseHandle(process);
            return result;
        }
        SIZE_T written = 0;
        if (nt.write(process, remotePath, const_cast<wchar_t*>(modulePath.c_str()), pathBytes, &written) < 0 ||
            written != pathBytes)
        {
            result.message = L"NtWriteVirtualMemory failed for path";
            WipeAndFree(process, remotePath, pathSize);
            CloseHandle(process);
            return result;
        }

        PVOID flag = nullptr;
        SIZE_T flagSize = 0x1000;
        if (nt.alloc(process, &flag, 0, &flagSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) < 0 || !flag)
        {
            result.message = L"NtAllocateVirtualMemory failed for flag";
            WipeAndFree(process, remotePath, pathSize);
            CloseHandle(process);
            return result;
        }
        DWORD zero = 0;
        nt.write(process, flag, &zero, sizeof(zero), &written);

        PVOID block = nullptr;
        PVOID stub = nullptr;
        const auto loader = MakeCallStub(reinterpret_cast<uintptr_t>(remotePath), remoteLoadLibrary,
                                         reinterpret_cast<uintptr_t>(flag));
        std::wstring error;
        if (!QueueStub(process, loader, &stub, &block, error))
        {
            result.message = L"Injection failed: " + error;
            WipeAndFree(process, flag, flagSize);
            WipeAndFree(process, remotePath, pathSize);
            CloseHandle(process);
            return result;
        }

        const bool loaded = WaitFlag(process, reinterpret_cast<uintptr_t>(flag), 15000);
        Sleep(50);
        if (block)
            WipeAndFree(process, block, 0x1000);
        if (stub)
            WipeAndFree(process, stub, loader.size());
        WipeAndFree(process, flag, flagSize);
        WipeAndFree(process, remotePath, pathSize);

        if (!loaded)
        {
            result.message = L"LoadLibraryW did not complete in time";
            CloseHandle(process);
            return result;
        }

        if (!WaitModule(process, L"Module.dll", 15000))
        {
            result.message = L"LoadLibraryW returned but Module.dll is not loaded";
            CloseHandle(process);
            return result;
        }
        moduleBase = GetRemoteModuleBase(pid, L"Module.dll");
    }

    uint32_t startRva = 0;
    if (FindExportRva(modulePath, "forma_emu_attach", startRva))
    {
        PVOID flag = nullptr;
        SIZE_T flagSize = 0x1000;
        if (nt.alloc(process, &flag, 0, &flagSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) < 0 || !flag)
        {
            result.message = L"NtAllocateVirtualMemory failed for attach flag";
            CloseHandle(process);
            return result;
        }
        DWORD zero = 0;
        SIZE_T written = 0;
        nt.write(process, flag, &zero, sizeof(zero), &written);

        PVOID block = nullptr;
        PVOID stub = nullptr;
        const auto attach = MakeCallStub(0, moduleBase + startRva, reinterpret_cast<uintptr_t>(flag));
        std::wstring error;
        if (!QueueStub(process, attach, &stub, &block, error))
        {
            result.message = L"Attach failed: " + error;
            WipeAndFree(process, flag, flagSize);
            CloseHandle(process);
            return result;
        }

        const bool attached = WaitFlag(process, reinterpret_cast<uintptr_t>(flag), 15000);
        Sleep(50);
        if (block)
            WipeAndFree(process, block, 0x1000);
        if (stub)
            WipeAndFree(process, stub, attach.size());
        WipeAndFree(process, flag, flagSize);

        if (attached)
        {
            result.ok = true;
            result.message = L"Injected Module.dll into pid " + std::to_wstring(pid);
        }
        else
        {
            result.message = L"Module.dll loaded but forma_emu_attach did not complete in time";
        }
    }
    else
    {
        result.ok = true;
        result.message = L"Injected Module.dll into pid " + std::to_wstring(pid) + L" (no start export)";
    }

    CloseHandle(process);
    return result;
}
} // namespace FormaUI
