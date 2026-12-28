#include"chatserver.hpp"
#include"chatservice.hpp"
#include<muduo/base/Logging.h>
#include<signal.h>
#include<unistd.h>
#include<sys/wait.h>
#include<time.h>

static const int  kMaxRestart      = 10;   // 短时间内最多连续重启次数，防止崩溃死循环
static const int  kRestartInterval = 2;    // 两次重启之间的间隔（秒）
static const int  kStableSeconds   = 60;   // 子进程稳定运行该秒数后，重置重启计数

// 信号处理函数必须异步信号安全，这里只置标志位，并把信号转发给子进程让它优雅退出
volatile sig_atomic_t g_stop  = 0;
volatile sig_atomic_t g_child = -1;        // 当前被看护的子进程 pid

void resethandler(int sig)
{
    g_stop = 1;
    if (g_child > 0)
        ::kill((pid_t)g_child, sig);       // 转发信号，让子进程优雅收尾
}

// 子进程：真正跑服务器（与原 main 逻辑一致）
static int runServer(const char* ip, uint16_t port)
{
    signal(SIGINT,  resethandler);
    signal(SIGTERM, resethandler);

    EventLoop loop;
    InetAddress listenAddr(ip, port);
    ChatServer server(&loop, listenAddr, "ChatServer");
    server.start();

    // 定时轮询退出标志，在事件循环线程里优雅收尾（此时做数据库操作是安全的）
    loop.runEvery(1.0, [&loop] {
        if (g_stop)
        {
            ChatService::instance()->serverClose();
            loop.quit();
        }
    });

    loop.loop();
    return 0;
}

int main(int argc, char* argv[])
{
    if (argc != 3)
    {
        LOG_ERROR << "Usage: ChatServer <ip> <port>";
        return 1;
    }
    const char* ip    = argv[1];
    uint16_t   port   = static_cast<uint16_t>(atoi(argv[2]));

    // 看护进程本身也响应退出信号
    signal(SIGINT,  resethandler);
    signal(SIGTERM, resethandler);

    int restarts = 0;

    for (;;)
    {
        if (g_stop)
            break;

        time_t born = time(nullptr);

        pid_t pid = fork();
        if (pid < 0)
        {
            LOG_ERROR << "fork failed";
            return 1;
        }
        if (pid == 0)
        {
            // 子进程：不再看护任何人，直接跑服务器
            g_child = -1;
            return runServer(ip, port);
        }

        // 父进程：阻塞等待子进程退出
        g_child = pid;
        int status = 0;
        waitpid(pid, &status, 0);

        if (g_stop)                 // 是用户要求退出的，不再重启
            break;

        bool crash = false;
        if (WIFSIGNALED(status))    // 段错误 / abort 等信号杀死
        {
            LOG_WARN << "child killed by signal " << WTERMSIG(status);
            crash = true;
        }
        else if (WIFEXITED(status))
        {
            int code = WEXITSTATUS(status);
            if (code == 0)
            {
                LOG_INFO << "server exited normally, watchdog quitting";
                break;              // 正常退出，无需重启
            }
            LOG_WARN << "child exit with code " << code;
            crash = true;
        }

        // 稳定运行过一段时间，视为偶发崩溃，重置计数，允许长期挂机
        if (time(nullptr) - born >= kStableSeconds)
            restarts = 0;

        restarts++;
        if (restarts > kMaxRestart)
        {
            LOG_ERROR << "too many restarts in a short time, giving up";
            return 1;
        }

        LOG_WARN << "restarting server (" << restarts << "/" << kMaxRestart
                 << ") in " << kRestartInterval << "s";
        sleep(kRestartInterval);
    }

    LOG_INFO << "watchdog exited";
    return 0;
}
