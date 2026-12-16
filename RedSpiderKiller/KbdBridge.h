#pragma once

#include <windows.h>

#include "JiyuKey.h"

// 键盘桥：课堂管理软件的键盘锁有两类，锁的位置不同，抢回来的办法也不同。
//
// 一、锁在用户态（红蜘蛛）——广播时在自己进程里装一个全局 WH_KEYBOARD_LL 把键吞掉。
//     锁既然在用户态，就能在用户态抢回来：
//
//   1. 我们也装一个 WH_KEYBOARD_LL，并且每 300ms 重装一次，保证排在钩子链首
//      （链首先被调用，能拿到事件；被吞掉的键连 GetAsyncKeyState 都不更新，
//       所以「轮询读键」这条退路不存在，只有抢链首一条路）
//   2. 抢到事件以后有两条路把键送进目标程序：
//
//   a) 注入（默认）：SendInput 把按键原样塞回系统输入队列。
//      对方的钩子只吞「物理」按键，对它自己也用得着的注入事件是放行的，
//      所以这条路能穿过去。走的是正常输入栈，所以输入法（含 Shift 切中英文、
//      候选词）、退格、方向键、Ctrl/Alt 快捷键、按住自动重复全部和真键盘一致。
//
//   b) 投递（兜底）：PostMessage(WM_CHAR/WM_KEYDOWN) 直接塞进目标窗口的消息队列。
//      只在目标进程权限比我们高（UIPI 会把注入静默丢掉）时使用。这条路绕过
//      输入法，只能出 ASCII，中文打不出来。
//
// 二、锁在驱动里（极域）——学生端在键盘过滤驱动 TDKeybd 里拦，按键到不了用户态，
//     抢钩子链首也好、注入也好，全都没用（连 Ctrl+Alt+Del 都被吃掉）。
//     这一类必须从驱动那一层解（详见 JiyuKey.h），用户态只剩一件事可做：
//     占住钩子链首、把按键原样放行，别给已经恢复的键盘再添乱。
//
// 因此这里有两套策略，按本机识别到的学生端自动选：
//   Strategy::Relay  红蜘蛛那套（钩子 + 注入 / 投递）
//   Strategy::Jiyu   极域那套（驱动解锁 + 只放行的直通钩子）
//
// 刻意不做的部分：
//   - 提权目标窗口的中文：注入被 UIPI 拦，投消息又绕不过输入法
//   - UWP 应用：不吃投递的消息，注入模式可以，投递模式不行
namespace KbdBridge
{
	// 键盘锁的形态不同，破法也不同
	enum class Strategy
	{
		// 红蜘蛛：锁在用户态钩子里 → 抢链首 + 把按键注入回去
		Relay,

		// 极域：锁在键盘过滤驱动里 → 让驱动别再拦，用户态钩子只放行不吞键
		Jiyu,
	};

	// 启动/停止后台线程（只起线程，不装钩子）
	void Start();
	void Stop();

	bool IsEnabled();
	void SetEnabled(bool enabled);

	// 选择破锁策略。默认 Relay（红蜘蛛那套），主程序会按当前捕获到的
	// 全屏广播窗口所属学生端自动切换，命令行可以强制指定
	void SetStrategy(Strategy strategy);
	Strategy GetStrategy();

	// 极域驱动最近一次解锁的结果，供界面提示用。
	// 还没尝试过（桥没开过，或者当前不是极域策略）时返回 NoDriver
	JiyuKey::Status GetJiyuStatus();

	// 仅自动化测试用：把注入进来的按键也当成物理键处理，
	// 这样测试程序可以用 SendInput 模拟打字。正常使用保持关闭
	void SetAllowInjected(bool allow);

	// 强制退回投递模式，不走注入（排查注入有问题时用，也可用 --kbd-post 指定）
	void SetForcePost(bool force);
}
