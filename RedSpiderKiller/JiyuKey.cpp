#include "stdafx.h"
#include "JiyuKey.h"

namespace
{
	const wchar_t* const JIYU_KEYBOARD_DEVICE = L"\\\\.\\TDKeybd";

	DWORD g_lastError = 0;

	// 打开极域键盘驱动留的控制设备。失败时的错误码区分得出来源：
	//   ERROR_FILE_NOT_FOUND  没装驱动
	//   ERROR_ACCESS_DENIED   驱动在，但没权限（需要管理员）
	HANDLE OpenKeyboardDevice()
	{
		return ::CreateFileW(JIYU_KEYBOARD_DEVICE,
			GENERIC_READ | GENERIC_WRITE,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			0,
			nullptr);
	}

	JiyuKey::Status ClassifyOpenFailure(DWORD error)
	{
		if (error == ERROR_ACCESS_DENIED)
		{
			return JiyuKey::Status::Denied;
		}

		return JiyuKey::Status::NoDriver;
	}
}

JiyuKey::Status JiyuKey::Probe()
{
	g_lastError = 0;

	HANDLE device = OpenKeyboardDevice();
	if (device == INVALID_HANDLE_VALUE)
	{
		g_lastError = ::GetLastError();
		return ClassifyOpenFailure(g_lastError);
	}

	::CloseHandle(device);

	return Status::Unlocked;
}

JiyuKey::Status JiyuKey::Unlock()
{
	g_lastError = 0;

	HANDLE device = OpenKeyboardDevice();
	if (device == INVALID_HANDLE_VALUE)
	{
		g_lastError = ::GetLastError();
		return ClassifyOpenFailure(g_lastError);
	}

	// 入参就是「禁用键盘锁」这一个布尔值，极域自己的工具也是这么发的
	BOOL disableLock = TRUE;
	DWORD returned = 0;

	BOOL ok = ::DeviceIoControl(device,
		IOCTL_UNLOCK_KEYBOARD,
		&disableLock,
		sizeof(disableLock),
		nullptr,
		0,
		&returned,
		nullptr);

	if (ok == FALSE)
	{
		g_lastError = ::GetLastError();
	}

	::CloseHandle(device);

	return (ok != FALSE) ? Status::Unlocked : Status::Failed;
}

DWORD JiyuKey::LastError()
{
	return g_lastError;
}

const wchar_t* JiyuKey::Describe(Status status)
{
	switch (status)
	{
	case Status::Unlocked:
		return L"极域键盘驱动已解除锁定";

	case Status::NoDriver:
		return L"未发现极域键盘驱动（本机没装极域，或该版本不带此驱动）";

	case Status::Denied:
		// 程序清单已经把权限要到管理员了，还打不开只可能是驱动对象被额外加固
		return L"极域键盘驱动拒绝访问（驱动对象可能被额外加固）";

	case Status::Failed:
		return L"极域键盘驱动拒绝了指令（驱动版本可能与预期不符）";

	default:
		return L"未知状态";
	}
}
