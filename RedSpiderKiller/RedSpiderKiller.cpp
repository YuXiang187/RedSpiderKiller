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

// 工具栏图标尺寸与间距
const int ICON_SIZE = 32;
const int ICON_GAP = 10;

// 捕获到广播窗口之后，复查学生端窗口状态的间隔（毫秒）
const DWORD REFRESH_INTERVAL = 300;

// 隐藏/显示 的快捷键：Ctrl+Alt+Home
//
// 用 RegisterHotKey 注册系统热键，而不是自己再装一个 WH_KEYBOARD_LL 去抢键：
// 键盘桥会按 300ms（极域模式 50ms）的节奏反复重装低级钩子，热键要是也挂在钩子链上，
// 会被自己的重装节奏打断。RegisterHotKey 走的是系统热键队列，完全不受钩子影响
const int HOTKEY_TOGGLE_AGENT = 1;
const UINT HOTKEY_MODIFIERS = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
const UINT HOTKEY_KEY = VK_HOME;

// 工具栏按钮的动作
enum class ToolAction
{
	OpenChrome,
	KeyboardBridge,
	Windowize,
	ToggleAgent,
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

	toolbarButtons.push_back({ ToolAction::Windowize,
		LoadIcon(hInstance, MAKEINTRESOURCE(IDI_WINDOWIZE)), std::wstring(), std::wstring() });

	toolbarButtons.push_back({ ToolAction::ToggleAgent, nullptr, std::wstring(), std::wstring() });

	toolbarButtons.push_back({ ToolAction::Exit,
		LoadIcon(hInstance, MAKEINTRESOURCE(IDI_EXIT)), std::wstring(), std::wstring() });
}

std::shared_ptr<Killer> killer = nullptr;

// 是否已经捕获到学生端的全屏广播窗口。
// 原来只是 WndProc 里的一个 static，挪到文件作用域是为了让快捷键那边也能读
bool g_agentWindowCaptured = false;

// 命令行强制指定过键盘策略（--kbd-jiyu / --kbd-relay）后，自动选择不再覆盖
bool g_strategyForced = false;

// 按当前捕获到的主广播窗口所属学生端同步键盘策略：
//   极域              → 驱动解锁 + 直通钩子
//   红蜘蛛 / Veyon 等 → 抢钩子链首 + 注入
// 还没捕获到广播窗口时保持当前策略（启动默认 Relay），避免广播开始前乱切
void SyncStrategyWithCapturedAgent()
{
	if (g_strategyForced || killer == nullptr)
	{
		return;
	}

	auto agentName = killer->GetPrimaryAgentName();
	if (agentName.empty())
	{
		return;
	}

	auto strategy = (agentName == L"极域")
		? KbdBridge::Strategy::Jiyu
		: KbdBridge::Strategy::Relay;

	if (KbdBridge::GetStrategy() != strategy)
	{
		KbdBridge::SetStrategy(strategy);
	}
}

// 广播窗口是否被我们切成了「窗口化」状态（带边框的普通窗口，不受包含窗口管理）
bool g_agentWindowWindowized = false;
// 当前被窗口化的那个窗口，以及它的原始样式和位置（兜底方案还原时要用）
HWND g_windowizedAgent = nullptr;
LONG g_windowizedStyle = 0;
RECT g_windowizedRect = { 0, 0, 0, 0 };
// 这次窗口化是「改样式」改出来的（学生端没有原生开关时），还原得走同一条路
bool g_windowizedByStyle = false;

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

	// 单实例：同一登录会话里只允许运行一个本程序。
	// 用 Local\ 命名互斥体按会话隔离：不同用户各自登录的桌面互不影响；
	// 同一会话重复启动会直接退出，避免多个工具栏和多套键盘钩子互相抢链首
	HANDLE singleInstanceMutex = ::CreateMutexW(nullptr, FALSE, L"Local\\RedSpiderKiller.SingleInstance");
	if (singleInstanceMutex == nullptr)
	{
		return FALSE;
	}

	if (::GetLastError() == ERROR_ALREADY_EXISTS)
	{
		::CloseHandle(singleInstanceMutex);
		::MessageBoxW(nullptr, L"RedSpiderKiller 已经在运行。", L"RedSpiderKiller",
			MB_OK | MB_ICONINFORMATION);
		return FALSE;
	}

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

	// 键盘锁锁在哪，跟学生端绑死：
	//   极域    锁在键盘过滤驱动 TDKeybd 里 → 必须从驱动那层解，钩子只能让路
	//   红蜘蛛  锁在自己进程的用户态钩子里 → 抢链首 + 注入
	// 默认启动时先用 Relay（广播还没开始时不知道会锁哪层），等全屏广播窗口被捕获后
	// 由 SyncStrategyWithCapturedAgent 按窗口所属学生端自动切换。
	// 命令行可以强制指定并锁死策略，不再自动切换
	auto strategy = KbdBridge::Strategy::Relay;
	g_strategyForced = false;

	if (HasSwitch(L"--kbd-jiyu"))
	{
		strategy = KbdBridge::Strategy::Jiyu;
		g_strategyForced = true;
	}

	// 放在后面，两个都带时以 --kbd-relay 为准
	if (HasSwitch(L"--kbd-relay"))
	{
		strategy = KbdBridge::Strategy::Relay;
		g_strategyForced = true;
	}

	KbdBridge::SetStrategy(strategy);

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

// 工具栏的「隐藏/显示」按钮和快捷键 Ctrl+Alt+Home 共用这一份逻辑，
// 两条路必须完全等价，所以只写一次
void ToggleAgentVisibility(HWND hWnd)
{
	// 广播已经被切成独立窗口：直接藏 / 显示那个窗口本身，
	// 这样「隐藏/显示」和 Ctrl+Alt+Home 在两种状态下都还能用
	if (g_agentWindowWindowized)
	{
		if (g_windowizedAgent != nullptr && ::IsWindow(g_windowizedAgent))
		{
			auto visible = (::GetWindowLong(g_windowizedAgent, GWL_STYLE) & WS_VISIBLE) != 0;
			::ShowWindow(g_windowizedAgent, visible ? SW_HIDE : SW_SHOW);
			InvalidateRect(hWnd, nullptr, TRUE);
		}

		return;
	}

	if (!g_agentWindowCaptured)
	{
		auto agents = killer->GetAgentNames();
		auto text = L"已识别到的学生端：" + (agents.empty() ? std::wstring(L"无") : agents) +
			L"\r\n\r\n全屏广播开始后会自动窗口化，\r\n窗口化后此按钮用于隐藏及显示，\r\n因此现在无效"
			L"（快捷键 Ctrl+Alt+Home 同样无效）。";
		MessageBox(hWnd, text.c_str(), L"按钮不可用", MB_OK);
		return;
	}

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

// ---------------------------------------------------------------------------
// 全屏 / 窗口化 切换
//
// 为什么需要这个按钮：我们把学生端的全屏广播窗口 SetParent 进了自己的包含窗口，
// 它就成了「子窗口」。子窗口没有自己的 DWM 表面，被拖动时系统来不及重画整块，
// 屏幕上就留下一条条残影（截图里那种拉丝）。只有把它变回带边框的顶层窗口，
// 它才重新拥有自己的绘制表面，拖动才是干净的。
//
// 极域自己就带这个开关：广播窗口里有个 ID 1004 的隐藏按钮，
// 发一条 WM_COMMAND + BM_CLICK 等于替用户点它一下（JiyuToolBox 用的就是这招）。
// 这样做的好处是学生端自己会把画布尺寸一起改对，画面不会被拉伸。
// 其它学生端没有这个按钮，退回「改窗口样式 + 改尺寸」的兜底方案。
// ---------------------------------------------------------------------------

// 让学生端自己的开关去切。返回 true 表示样式真的变了，说明它接受了这条命令
bool ToggleAgentWindowNative(HWND agent)
{
	auto before = ::GetWindowLong(agent, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME);

	// 命令格式照抄 JiyuToolBox：(BM_CLICK << 16) | 控件 ID
	::PostMessageW(agent, WM_COMMAND, (BM_CLICK << 16) | 1004, 0);

	// 它是异步处理的，等一小会儿再看样式有没有变。等不到就当它没有这个开关
	for (int attempt = 0; attempt < 8; ++attempt)
	{
		::Sleep(60);

		if (!::IsWindow(agent))
		{
			return false;
		}

		auto now = ::GetWindowLong(agent, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME);
		if (now != before)
		{
			return true;
		}
	}

	return false;
}

// 兜底方案：把弹出式全屏窗口改造为普通可拖动窗口
void WindowizeAgentByStyle(HWND agent)
{
	::GetWindowRect(agent, &g_windowizedRect);
	g_windowizedStyle = ::GetWindowLong(agent, GWL_STYLE);

	auto style = g_windowizedStyle;
	style &= ~static_cast<LONG>(WS_POPUP);
	style |= WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;

	::SetWindowLong(agent, GWL_STYLE, style);

	// 占屏幕七成，按原来的宽高比缩放，居中
	auto sourceWidth = g_windowizedRect.right - g_windowizedRect.left;
	auto sourceHeight = g_windowizedRect.bottom - g_windowizedRect.top;
	if (sourceWidth <= 0 || sourceHeight <= 0)
	{
		sourceWidth = screenWidth;
		sourceHeight = screenHeight;
	}

	auto width = screenWidth * 7 / 10;
	auto height = width * sourceHeight / sourceWidth;

	if (height > screenHeight * 7 / 10)
	{
		height = screenHeight * 7 / 10;
		width = height * sourceWidth / sourceHeight;
	}

	auto x = (screenWidth - width) / 2;
	auto y = (screenHeight - height) / 2;

	::SetWindowPos(agent, HWND_TOP, x, y, width, height, SWP_FRAMECHANGED | SWP_SHOWWINDOW);

	// 强制整块重画：尺寸变了但学生端不一定知道，留旧内容在屏上就是残影
	::RedrawWindow(agent, nullptr, nullptr,
		RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

// 还原兜底方案改过的样式和尺寸
void RestoreAgentByStyle(HWND agent)
{
	::SetWindowLong(agent, GWL_STYLE, g_windowizedStyle);

	::SetWindowPos(agent, HWND_TOP,
		g_windowizedRect.left, g_windowizedRect.top,
		g_windowizedRect.right - g_windowizedRect.left,
		g_windowizedRect.bottom - g_windowizedRect.top,
		SWP_FRAMECHANGED | SWP_SHOWWINDOW);

	::RedrawWindow(agent, nullptr, nullptr,
		RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

// 最后一道兜底：不管原来什么样式，强行改回无边全屏
void ForceFullscreenByStyle(HWND agent)
{
	auto style = ::GetWindowLong(agent, GWL_STYLE);
	style &= ~static_cast<LONG>(WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
	style |= WS_POPUP;

	::SetWindowLong(agent, GWL_STYLE, style);
	::SetWindowPos(agent, HWND_TOP, 0, 0, screenWidth, screenHeight, SWP_FRAMECHANGED | SWP_SHOWWINDOW);

	::RedrawWindow(agent, nullptr, nullptr,
		RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

void ToggleBroadcastWindowize(HWND hWnd)
{
	if (!g_agentWindowWindowized)
	{
		auto agent = killer->GetPrimaryAgentWindow();
		if (agent == nullptr || !::IsWindow(agent))
		{
			MessageBox(hWnd,
				L"还没有捕获到全屏广播窗口。\r\n\r\n"
				L"学生端开始广播之后，这个按钮才能把广播切成可以拖着走的窗口。",
				L"按钮不可用", MB_OK);
			return;
		}

		// 先从包含窗口里摘出来，再把包含窗口收起来：
		// 留着 SetParent 的话它还是子窗口，拖动照样残影，
		// 而且包含窗口会留下一整屏黑色盖住桌面
		killer->ReleaseAgentWindows();
		killer->Hide();

		g_windowizedAgent = agent;

		g_windowizedByStyle = !ToggleAgentWindowNative(agent);
		if (g_windowizedByStyle)
		{
			WindowizeAgentByStyle(agent);
		}

		g_agentWindowWindowized = true;

		// 交给窗口化状态自己管，别再让计时器把它塞回包含窗口
		g_agentWindowCaptured = false;
		return;
	}

	// 切回全屏
	auto agent = g_windowizedAgent;

	g_agentWindowWindowized = false;
	g_windowizedAgent = nullptr;

	if (agent != nullptr && ::IsWindow(agent))
	{
		if (g_windowizedByStyle)
		{
			RestoreAgentByStyle(agent);
		}
		else if (!ToggleAgentWindowNative(agent))
		{
			// 原生开关忽然不灵了（学生端换了窗口），强行改回无边全屏
			ForceFullscreenByStyle(agent);
		}
	}

	g_windowizedByStyle = false;
	g_agentWindowCaptured = false;

	// 下一次计时器轮询会把窗口重新捕获进包含窗口（AcquireAgentWindow + Window + Show）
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

		// Ctrl+Alt+Home：跟工具栏的隐藏/显示按钮完全等价（见 ToggleAgentVisibility）
		if (!RegisterHotKey(hWnd, HOTKEY_TOGGLE_AGENT, HOTKEY_MODIFIERS, HOTKEY_KEY))
		{
			// 被别的程序占了也不影响按钮，说清楚就行，别让用户按了没反应还以为坏了
			MessageBox(hWnd,
				L"快捷键 Ctrl+Alt+Home 注册失败，可能已被其他程序占用。\r\n\r\n"
				L"工具栏的隐藏/显示按钮不受影响，可以直接点击使用。",
				L"快捷键不可用", MB_OK | MB_ICONWARNING);
		}
		break;
	}

	case WM_HOTKEY:
	{
		if (static_cast<int>(wParam) == HOTKEY_TOGGLE_AGENT)
		{
			ToggleAgentVisibility(hWnd);
		}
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

		// 广播被切成独立窗口期间，不再自动捕获：
		// 它现在归用户自己摆弄，再塞回包含窗口就又变回子窗口，拖动照样残影
		if (g_agentWindowWindowized)
		{
			// 广播结束（窗口没了）就退出窗口化状态，让正常的捕获逻辑接手
			if (g_windowizedAgent == nullptr || !::IsWindow(g_windowizedAgent))
			{
				g_agentWindowWindowized = false;
				g_windowizedAgent = nullptr;
				g_windowizedByStyle = false;
				g_agentWindowCaptured = false;
				lastProbe = 0;
			}
		}

		// 查找并捕获学生端的全屏广播窗口（学生端未广播时抓不到）
		if (!g_agentWindowWindowized && !g_agentWindowCaptured)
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
					g_agentWindowCaptured = true;

					// 广播窗口刚出来：按它属于哪款学生端决定用哪套破锁策略
					SyncStrategyWithCapturedAgent();
				}
			}
		}
		else if (!g_agentWindowWindowized)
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
					g_agentWindowCaptured = false;
					lastRefresh = 0;
					lastProbe = 0;
					hiddenTicks = 0;
				}
				else
				{
					// 广播窗口还在：重新按所属学生端同步策略（切换后内部会立即应用）
					SyncStrategyWithCapturedAgent();

					if (!killer->IsAgentWindowShowing())
					{
						// 学生端偶尔会把自己的窗口藏一下再显示（重画、切换全屏状态）。
						// 只藏一两个采样周期就当成广播结束的话，会不停地
						// 收起容器 -> 重新捕获，屏幕跟着闪。连续几次都不显示才算结束
						if (++hiddenTicks >= 3)
						{
							killer->CloseAgentWindow();
							g_agentWindowCaptured = false;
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
				if (KbdBridge::IsEnabled())
				{
					KbdBridge::SetEnabled(false);
					InvalidateRect(hWnd, nullptr, TRUE);
					break;
				}

				// 驱动指令在这里同步发一次，好在界面上当场给出结果；
				// 桥的工作线程随后还会再发一次，这个指令是幂等的（同一个 TRUE 置同一个标志），
				// 重发没有副作用
				auto isJiyu = (KbdBridge::GetStrategy() == KbdBridge::Strategy::Jiyu);

				auto driverStatus = JiyuKey::Status::NoDriver;
				if (isJiyu)
				{
					driverStatus = JiyuKey::Unlock();
				}

				KbdBridge::SetEnabled(true);

				// 驱动这层没解开时要说清楚：钩子已经开了，但它管不到驱动，
				// 否则用户会对着"图标亮了键盘还是不能打字"发懵
				if (isJiyu && driverStatus != JiyuKey::Status::Unlocked)
				{
					auto text = std::wstring(JiyuKey::Describe(driverStatus)) +
						L"\r\n\r\n键盘钩子已开启，但它管不到驱动这一层，键盘可能仍然被锁。";
					MessageBox(hWnd, text.c_str(), L"未能解除极域键盘锁", MB_OK | MB_ICONWARNING);
				}

				InvalidateRect(hWnd, nullptr, TRUE);
				break;
			}

			case ToolAction::Windowize:
			{
				ToggleBroadcastWindowize(hWnd);
				InvalidateRect(hWnd, nullptr, TRUE);
				break;
			}

			case ToolAction::ToggleAgent:
			{
				ToggleAgentVisibility(hWnd);
				break;
			}

			case ToolAction::Exit:
			{
				auto mbresult = MessageBox(hWnd, L"关闭后学生端会恢复到原始状态，确定关闭吗？\r\n\r\n"
					L"（极域的键盘驱动解锁是单向的，要恢复得重启极域服务或重载驱动）", L"警告", MB_YESNO);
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
		UnregisterHotKey(hWnd, HOTKEY_TOGGLE_AGENT);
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