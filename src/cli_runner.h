#ifndef CLI_RUNNER_H
#define CLI_RUNNER_H

#include <QString>
#include <QStringList>

/**
 * 无界面打包入口。
 *
 * <p>用法:</p>
 * <pre>
 *   AntiHackerX --cli &lt;输入.jar&gt; [--out &lt;输出目录&gt;] [--force-template]
 * </pre>
 *
 * <p>全自动:读配置文件 → 跑完整条加壳流水线 → 实时把日志打到 stdout。
 * 不需要桌面环境(不创建 MainWindow),可以在 CI / Docker / 纯 SSH 里跑。</p>
 *
 * <h3>退出码</h3>
 * <table>
 *   <tr><td>0</td><td>成功</td></tr>
 *   <tr><td>1</td><td>命令行参数有误</td></tr>
 *   <tr><td>2</td><td>配置文件缺失(已生成模板,请先编辑再重跑)</td></tr>
 *   <tr><td>3</td><td>运行环境不完整(缺 Java / 依赖)</td></tr>
 *   <tr><td>4</td><td>加壳失败</td></tr>
 * </table>
 *
 * <p>CI 里只需要判断退出码是否为 0 —— 不要依赖日志文本。</p>
 */
namespace CliRunner {

/** 是否应走 CLI 模式(参数里出现 --cli) */
bool isCliInvocation(const QStringList &args);

/**
 * 执行 CLI 打包。返回进程退出码。
 * @param args 完整参数列表(含 argv[0])
 */
int run(const QStringList &args);

} // namespace CliRunner

#endif // CLI_RUNNER_H
