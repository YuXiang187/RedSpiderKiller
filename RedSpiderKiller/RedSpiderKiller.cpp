#include "stdafx.h"
#include "RedSpiderKiller.h"

#include "Killer.h"
#include "KbdBridge.h"
#include "Launcher.h"

#include <shellapi.h>

#define MAX_LOADSTRING 100

// 命令行里是否带了指定开关（用 CommandLineToArgvW 解析，不依赖 lpCmdLine）
bool HasSwitch(const wchar_t* name)
{
	int argc = 0;
	LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
	if (argv == nullptr)
	{
		return false;
	}

	bool found = false;
	for (int i = 1; i < argc && !found; ++i)
	{
		if (::lstrcmpiW(argv[i], name) == 0)
		{
			found = true;
		}
	}

	::LocalFree(argv);

	return found;
}

// 命令行里某个开关后面的整数，比如 --wait-pid 1234 里的 1234；没带返回 0
DWORD SwitchValue(const wchar_t* name)
{
	int argc = 0;
	LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
	if (argv == nullptr)
	{
		return 0;
	}

	DWORD value = 0;
	for (int i = 1; i + 1 < argc; ++i)
	{
		if (::lstrcmpiW(argv[i], name) == 0)
		{
			value = static_cast<DWORD>(::wcstoul(argv[i + 1], nullptr, 10));
			break;
		}
	}

	::LocalFree(argv);

	return value;
}

// 由「重启」按钮拉起来的新进程会带 --wait-pid <旧进程 PID>：
// 先等旧进程彻底退出再初始化，免得两个实例同时装键盘钩子、同时抢广播窗口
void WaitForPreviousInstance()
{
	auto pid = SwitchValue(L"--wait-pid");
	if (pid == 0)
	{
		return;
	}

	HANDLE previous = ::OpenProcess(SYNCHRONIZE, FALSE, pid);
	if (previous == nullptr)
	{
		return;
	}

	// 旧进程卡住也别一直等，10 秒后照常起来
	::WaitForSingleObject(previous, 10000);
	::CloseHandle(previous);
}

// 用同样的参数重新启动自己。返回 false 表示新进程没起来
bool RestartSelf()
{
	wchar_t path[MAX_PATH] = {};
	if (::GetModuleFileNameW(nullptr, path, MAX_PATH) == 0)
	{
		return false;
	}

	std::wstring commandLine = L"\"" + std::wstring(path) + L"\"";

	// 重拼命令行时把上一轮留下的 --wait-pid 丢掉：SwitchValue 只认第一个匹配，
	// 留着的话下次重启等的就是个早就退出的进程，等于没等
	int argc = 0;
	LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
	if (argv != nullptr)
	{
		for (int i = 1; i < argc; ++i)
		{
			if (::lstrcmpiW(argv[i], L"--wait-pid") == 0)
			{
				++i;
				continue;
			}

			commandLine += L" ";
			// 带空格的参数重新加上引号，CommandLineToArgvW 那头才能原样还原
			if (::wcschr(argv[i], L' ') != nullptr)
			{
				commandLine += L"\"" + std::wstring(argv[i]) + L"\"";
			}
			else
			{
				commandLine += argv[i];
			}
		}

		::LocalFree(argv);
	}

	commandLine += L" --wait-pid " + std::to_wstring(::GetCurrentProcessId());

	std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
	buffer.push_back(L'\0');

	STARTUPINFOW startupInfo = {};
	startupInfo.cb = sizeof(startupInfo);
	PROCESS_INFORMATION processInfo = {};

	// 第一个参数单独给路径，命令行里带不带引号都不影响解析
	if (!::CreateProcessW(path, buffer.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
		&startupInfo, &processInfo))
	{
		return false;
	}

	::CloseHandle(processInfo.hThread);
	::CloseHandle(processInfo.hProcess);

	return true;
}

// 工具栏图标尺寸与间距
const int ICON_SIZE = 32;
const int ICON_GAP = 10;

// 捕获到广播窗口之后，复查学生端窗口状态的间隔（毫秒）
const DWORD REFRESH_INTERVAL = 300;

// 工具栏按钮的动作
enum class ToolAction
{
	OpenChrome,
	KeyboardBridge,
	ToggleAgent,
	Restart,
	Exit,
};

// 启动 Chrome 时带的参数：
//   关掉后台联网与组件自动更新，首页和首个标签页都指向必应
const wchar_t* CHROME_ARGUMENTS =
	L"--disable-background-networking --disable-component-update "
	L"--homepage=\"https://cn.bing.com/\" \"https://cn.bing.com\"";

struct ToolbarButton
{
	ToolAction action;
	// 固定图标；ToggleAgent 的图标随显示状态变化，绘制时再取
	HICON icon;
	// 外部程序的完整路径，仅 Open* 动作使用
	std::wstring path;
	// 启动参数，仅 Open* 动作使用，可以为空
	std::wstring arguments;
};

// 只放真正可用的按钮：找不到的程序不占位置
std::vector<ToolbarButton> toolbarButtons;

// 工具栏宽度，始终只有一列
int ToolbarWidth()
{
	return ICON_GAP + (ICON_SIZE + ICON_GAP) * 1;
}

// 工具栏高度，随按钮个数变化
int ToolbarHeight()
{
	return ICON_GAP + (ICON_SIZE + ICON_GAP) * static_cast<int>(toolbarButtons.size());
}

// 第 index 个图标的顶部坐标
int IconTop(int index)
{
	return ICON_GAP + (ICON_SIZE + ICON_GAP) * index;
}

// 点击位置是否落在某个图标上
bool HitIcon(int x, int y, int top)
{
	return x > ICON_GAP && y > top && x < ICON_GAP + ICON_SIZE && y < top + ICON_SIZE;
}

// 按实际可用的程序组装工具栏
void BuildToolbar(HINSTANCE hInstance)
{
	toolbarButtons.clear();

	auto chromePath = Launcher::FindChrome();
	if (!chromePath.empty())
	{
		toolbarButtons.push_back({ ToolAction::OpenChrome, Launcher::LoadIcon32(chromePath),
			chromePath, CHROME_ARGUMENTS });
	}

	toolbarButtons.push_back({ ToolAction::KeyboardBridge,
		LoadIcon(hInstance, MAKEINTRESOURCE(IDI_KEY)), std::wstring(), std::wstring() });

	toolbarButtons.push_back({ ToolAction::ToggleAgent, nullptr, std::wstring(), std::wstring() });

	// 重启放在退出上面，两个都是结束类操作，挨着放好找
	toolbarButtons.push_back({ ToolAction::Restart,
		LoadIcon(hInstance, MAKEINTRESOURCE(IDI_RESTART)), std::wstring(), std::wstring() });

	toolbarButtons.push_back({ ToolAction::Exit,
		LoadIcon(hInstance, MAKEINTRESOURCE(IDI_EXIT)), std::wstring(), std::wstring() });
}

std::shared_ptr<Killer> killer = nullptr;

HINSTANCE hInst;
WCHAR szTitle[MAX_LOADSTRING];
WCHAR szWindowClass[MAX_LOADSTRING];

ATOM                MyRegisterClass(HINSTANCE hInstance);
BOOL                InitInstance(HINSTANCE, int);
LRESULT CALLBACK    WndProc(HWND, UINT, WPARAM, LPARAM);

// 创建包含窗口用的函数
WCHAR szWindowClassTopWindow[] = L"TopWindow";
ATOM				MyRegisterClassTopWindow(HINSTANCE hInstance);
LRESULT CALLBACK	WndProcTopWindow(HWND, UINT, WPARAM, LPARAM);

int screenWidth;
int screenHeight;

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
	_In_opt_ HINSTANCE hPrevInstance,
	_In_ LPWSTR    lpCmdLine,
	_In_ int       nCmdShow)
{
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);

	// 由「重启」按钮拉起来的进程：等旧实例退干净再往下走
	WaitForPreviousInstance();

	LoadStringW(hInstance, IDS_APP_TITLE, szTitle, MAX_LOADSTRING);
	LoadStringW(hInstance, IDC_REDSPIDERKILLER, szWindowClass, MAX_LOADSTRING);
	MyRegisterClass(hInstance);
	MyRegisterClassTopWindow(hInstance);

	if (!InitInstance(hInstance, nCmdShow))
	{
		return FALSE;
	}

	HACCEL hAccelTable = LoadAccelerators(hInstance, MAKEINTRESOURCE(IDC_REDSPIDERKILLER));

	MSG msg;

	while (GetMessage(&msg, nullptr, 0, 0))
	{
		if (!TranslateAccelerator(msg.hwnd, hAccelTable, &msg))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}

	return (int)msg.wParam;
}

ATOM MyRegisterClass(HINSTANCE hInstance)
{
	WNDCLASSEXW wcex;

	wcex.cbSize = sizeof(WNDCLASSEX);

	wcex.style = CS_HREDRAW | CS_VREDRAW;
	wcex.lpfnWndProc = WndProc;
	wcex.cbClsExtra = 0;
	wcex.cbWndExtra = 0;
	wcex.hInstance = hInstance;
	wcex.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_REDSPIDERKILLER));
	wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wcex.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
	wcex.lpszMenuName = nullptr;
	wcex.lpszClassName = szWindowClass;
	wcex.hIconSm = LoadIcon(wcex.hInstance, MAKEINTRESOURCE(IDI_SMALL));

	return RegisterClassExW(&wcex);
}

// 注册包含窗口类
ATOM MyRegisterClassTopWindow(HINSTANCE hInstance)
{
	WNDCLASSEXW wcex;

	wcex.cbSize = sizeof(WNDCLASSEX);

	// 不重画、不擦背景：包含窗口整块被学生端窗口盖住，一旦它自己擦一次背景，
	// 露出来的就是一整屏底色，看着就是闪一下
	wcex.style = 0;
	wcex.lpfnWndProc = WndProcTopWindow;
	wcex.cbClsExtra = 0;
	wcex.cbWndExtra = 0;
	wcex.hInstance = hInstance;
	wcex.hIcon = nullptr;
	wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wcex.hbrBackground = nullptr;
	wcex.lpszMenuName = nullptr;
	wcex.lpszClassName = szWindowClassTopWindow;
	wcex.hIconSm = nullptr;

	return RegisterClassExW(&wcex);
}

BOOL InitInstance(HINSTANCE hInstance, int nCmdShow)
{
	killer = Killer::Create();

	hInst = hInstance;

	// 先确定有哪些按钮，再按实际数量决定工具栏高度
	BuildToolbar(hInstance);

	screenWidth = GetSystemMetrics(SM_CXSCREEN);
	screenHeight = GetSystemMetrics(SM_CYSCREEN);

	HWND hWnd = CreateWindowEx(WS_EX_TOOLWINDOW, szWindowClass, szTitle, WS_POPUP,
		screenWidth - ToolbarWidth(), screenHeight / 3, ToolbarWidth(), ToolbarHeight(), nullptr, nullptr, hInstance, nullptr);

	if (!hWnd)
	{
		return FALSE;
	}

	// 创建包含窗口并设置，全屏无边框
	auto topWindow = CreateWindowEx(WS_EX_TOOLWINDOW, szWindowClassTopWindow, szTitle, WS_POPUP | WS_CLIPCHILDREN,
		0, 0, screenWidth, screenHeight, nullptr, nullptr, hInstance, nullptr);
	killer->SetTopWindow(topWindow);

	// 初始化
	if (!killer->Init())
	{
		auto mbresult = MessageBox(hWnd,
			L"未检测到已适配的学生端。\r\n\r\n"
			L"本程序支持：红蜘蛛 7.2（REDAgent.exe）、Veyon（veyon-worker.exe）、\r\n"
			L"极域课堂管理系统 V6（StudentMain.exe）。\r\n\r\n"
			L"请先启动其中一款，或者手动选择学生端程序。",
			szTitle, MB_OKCANCEL);
		if (mbresult == IDOK)
		{
			// 自动获取失败，手动填写
			static TCHAR szFileName[MAX_PATH];
			static TCHAR szTitleName[MAX_PATH];
			static TCHAR szFilter[] = TEXT("Execute Files(*.EXE)\0*.exe\0\0");

			OPENFILENAME ofn;
			ofn.lStructSize = sizeof(OPENFILENAME);
			ofn.hwndOwner = hWnd;
			ofn.hInstance = nullptr;
			ofn.lpstrFilter = szFilter;
			ofn.lpstrCustomFilter = nullptr;
			ofn.nMaxCustFilter = 0;
			ofn.nFilterIndex = 0;
			ofn.lpstrFile = szFileName;
			ofn.nMaxFile = MAX_PATH;
			ofn.lpstrFileTitle = szTitleName;
			ofn.nMaxFileTitle = MAX_PATH;
			ofn.lpstrInitialDir = nullptr;
			ofn.lpstrTitle = nullptr;
			ofn.Flags = 0;
			ofn.nFileOffset = 0;
			ofn.nFileExtension = 0;
			ofn.lpstrDefExt = TEXT("exe");
			ofn.lCustData = 0;
			ofn.lpfnHook = nullptr;
			ofn.lpTemplateName = nullptr;
			if (GetOpenFileName(&ofn))
			{
				killer->SetFilePath(std::wstring(szFileName));
			}
			else
			{
				return FALSE;
			}
		}
		else
		{
			return FALSE;
		}
	}

	// 键盘桥：先起线程备用，默认不装钩子（不做隐式全局读键）
	KbdBridge::Start();

	if (HasSwitch(L"--kbd-bridge"))
	{
		KbdBridge::SetEnabled(true);
	}

	// 只给自动化测试用：允许把注入的按键也当成物理键处理
	if (HasSwitch(L"--kbd-allow-injected"))
	{
		KbdBridge::SetAllowInjected(true);
	}

	// 排查用：强制退回投消息模式（中文会失效），确认是不是注入那条路的问题
	if (HasSwitch(L"--kbd-post"))
	{
		KbdBridge::SetForcePost(true);
	}

	ShowWindow(hWnd, nCmdShow);
	UpdateWindow(hWnd);

	return TRUE;
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	// 图标
	static HICON iconHide = LoadIcon(hInst, MAKEINTRESOURCE(IDI_HIDE));
	static HICON iconShow = LoadIcon(hInst, MAKEINTRESOURCE(IDI_SHOW));
	// 窗口的 X 坐标
	static int posX = screenWidth - ToolbarWidth();
	// 鼠标是否进入了窗口（不保证没有出去）
	static bool isMouseEntered = true;
	// 是否已经捕获到学生端的全屏广播窗口
	static bool agentWindowCaptured = false;
	// 查找广播窗口的轮询计时
	static DWORD lastProbe = 0;
	// 复查计时，已经捕获之后每隔一段时间再看一眼
	static DWORD lastRefresh = 0;
	// 上次设置工具栏位置时的 X 坐标
	static int lastPosX = 0x7FFFFFFF;
	// 上次补置顶的时间
	static DWORD lastAssert = 0;
	// 学生端窗口连续不可见的次数（用来区分"闪一下"和"真的结束了"）
	static int hiddenTicks = 0;
	// 计时，隐藏
	static int timeCount = 0;


	switch (message)
	{
	case WM_CREATE:
	{
		// 所有计时都用一个计时器
		SetTimer(hWnd, 0, 1, nullptr);
		break;
	}

	case WM_MOUSEMOVE:
	{
		isMouseEntered = true;
		timeCount = 0;
		break;
	}

	case WM_TIMER:
	{
		auto now = ::GetTickCount();

		// 查找并捕获学生端的全屏广播窗口（学生端未广播时抓不到）
		if (!agentWindowCaptured)
		{
			// 按 REFRESH_INTERVAL 轮询，不要跟着 1ms 计时器跑：
			// 每秒几十次 EnumWindows + OpenProcess 只会让窗口管理器空转
			if (now - lastProbe >= REFRESH_INTERVAL)
			{
				lastProbe = now;

				if (killer->AcquireAgentWindow())
				{
					killer->Window();
					killer->Show();
					agentWindowCaptured = true;
				}
			}
		}
		else
		{
			// 学生端可能重建窗口，或者把窗口从包含窗口里抢回桌面，隔一会儿复查一次。
			// 计时用 GetTickCount 而不是计时器次数：WM_TIMER 的实际精度只有十几毫秒
			if (now - lastRefresh >= REFRESH_INTERVAL)
			{
				lastRefresh = now;

				if (!killer->RefreshAgentWindows())
				{
					// 捕获到的窗口一个都不剩（学生端重启）
					killer->CloseAgentWindow();
					agentWindowCaptured = false;
					lastRefresh = 0;
					lastProbe = 0;
					hiddenTicks = 0;
				}
				else if (!killer->IsAgentWindowShowing())
				{
					// 学生端偶尔会把自己的窗口藏一下再显示（重画、切换全屏状态）。
					// 只藏一两个采样周期就当成广播结束的话，会不停地
					// 收起容器 -> 重新捕获，屏幕跟着闪。连续几次都不显示才算结束
					if (++hiddenTicks >= 3)
					{
						killer->CloseAgentWindow();
						agentWindowCaptured = false;
						lastRefresh = 0;
						lastProbe = 0;
						hiddenTicks = 0;
					}
				}
				else
				{
					hiddenTicks = 0;
				}
			}
		}
		// 工具栏显示与隐藏
		if (isMouseEntered && posX > screenWidth - ToolbarWidth())
		{
			posX -= 5;
		}
		if (!isMouseEntered && posX < screenWidth - 5)
		{
			posX += 5;
		}
		if (timeCount++ >= 250)
		{
			timeCount = 0;
			isMouseEntered = false;
		}

		// 位置没变就别重复 SetWindowPos。每秒几十次的置顶操作会让顶层窗口带
		// 反复重算，被包含的广播窗口跟着闪。只在需要时动，另外每秒补一次置顶
		if (posX != lastPosX || (killer->IsInited() && now - lastAssert >= 1000))
		{
			auto swp = SWP_NOSIZE | SWP_NOACTIVATE;
			if (!killer->IsInited())
			{
				swp |= SWP_NOZORDER;
			}

			SetWindowPos(hWnd, HWND_TOPMOST, posX, screenHeight / 3, 0, 0, swp);
			lastPosX = posX;
			lastAssert = now;
		}
		break;
	}

	case WM_LBUTTONUP:
	{
		auto x = LOWORD(lParam);
		auto y = HIWORD(lParam);

		for (size_t i = 0; i < toolbarButtons.size(); ++i)
		{
			if (!HitIcon(x, y, IconTop(static_cast<int>(i))))
			{
				continue;
			}

			const auto& button = toolbarButtons[i];
			switch (button.action)
			{
			case ToolAction::OpenChrome:
			{
				if (!Launcher::Open(button.path, button.arguments))
				{
					auto failureText = L"启动失败：\r\n" + button.path;
					MessageBox(hWnd, failureText.c_str(), L"打开失败", MB_OK);
				}
				break;
			}

			case ToolAction::KeyboardBridge:
			{
				KbdBridge::SetEnabled(!KbdBridge::IsEnabled());
				InvalidateRect(hWnd, nullptr, TRUE);
				break;
			}

			case ToolAction::ToggleAgent:
			{
				if (agentWindowCaptured)
				{
					if (killer->IsHide())
					{
						killer->Show();
					}
					else
					{
						killer->Hide();
					}
					InvalidateRect(hWnd, nullptr, TRUE);
				}
				else
				{
					auto agents = killer->GetAgentNames();
					auto text = L"已识别到的学生端：" + (agents.empty() ? std::wstring(L"无") : agents) +
						L"\r\n\r\n全屏广播开始后会自动窗口化，\r\n窗口化后此按钮用于隐藏及显示，\r\n因此现在无效。";
					MessageBox(hWnd, text.c_str(), L"按钮不可用", MB_OK);
				}
				break;
			}

			case ToolAction::Restart:
			{
				auto mbresult = MessageBox(hWnd,
					L"重启会先关闭本程序，然后按原来的方式重新打开。\r\n\r\n确定重启吗？",
					L"重启", MB_YESNO | MB_ICONQUESTION);
				if (mbresult == IDYES)
				{
					if (!RestartSelf())
					{
						MessageBox(hWnd, L"重启失败：无法启动新的进程。", L"错误",
							MB_OK | MB_ICONERROR);
						break;
					}

					// 和退出走同一条收尾路径：停计时器、卸键盘钩子、结束消息循环。
					// 新进程带着 --wait-pid 起来，等这边退干净了才开始干活
					SendMessage(hWnd, WM_DESTROY, 0, 0);
				}
				break;
			}

			case ToolAction::Exit:
			{
				auto mbresult = MessageBox(hWnd, L"关闭后红蜘蛛会恢复到原始状态，确定关闭吗？", L"警告", MB_YESNO);
				if (mbresult == IDYES)
				{
					SendMessage(hWnd, WM_DESTROY, 0, 0);
				}
				break;
			}
			}

			break;
		}

		break;
	}

	case WM_PAINT:
	{
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint(hWnd, &ps);

		// 只画真实存在的按钮，隐藏/显示按钮的图标随状态切换
		for (size_t i = 0; i < toolbarButtons.size(); ++i)
		{
			const auto& button = toolbarButtons[i];

			auto icon = button.icon;
			if (button.action == ToolAction::ToggleAgent)
			{
				icon = killer->IsHide() ? iconShow : iconHide;
			}

			if (icon == nullptr)
			{
				continue;
			}

			// 键盘桥是否开启，画成灰的/彩色的区分，一眼能看出状态
			if (button.action == ToolAction::KeyboardBridge && !KbdBridge::IsEnabled())
			{
				DrawState(hdc, nullptr, nullptr, reinterpret_cast<LPARAM>(icon), 0,
					ICON_GAP, IconTop(static_cast<int>(i)), ICON_SIZE, ICON_SIZE,
					DST_ICON | DSS_DISABLED);
				continue;
			}

			DrawIconEx(hdc, ICON_GAP, IconTop(static_cast<int>(i)), icon,
				ICON_SIZE, ICON_SIZE, 0, nullptr, DI_NORMAL);
		}

		EndPaint(hWnd, &ps);
		break;
	}

	case WM_DESTROY:
	{
		KillTimer(hWnd, 0);
		KbdBridge::Stop();
		PostQuitMessage(0);
		break;
	}

	default:
		return DefWindowProc(hWnd, message, wParam, lParam);
	}
	return 0;
}

// 包含窗口的窗口过程，啥都不干
LRESULT CALLBACK WndProcTopWindow(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message)
	{
	case WM_SETFOCUS:
		SetFocus(hWnd);
		break;

	case WM_DESTROY:
		PostQuitMessage(0);
		break;

	default:
		return DefWindowProc(hWnd, message, wParam, lParam);
	}
	return 0;
}