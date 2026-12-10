#ifndef CLI_CONFIG_H
#define CLI_CONFIG_H

#include <QString>
#include <QStringList>

#include "packer_pipeline.h"

/**
 * CLI 模式的配置文件(ini 格式,和用户手改起来最不容易出错)。
 *
 * <h3>为什么用"配置文件 + 自动生成模板",而不是一堆命令行开关</h3>
 *
 * 一次加壳有 20 多个选项,全塞到命令行既难记也难复用。配置文件天然可版本化、
 * 可对比、可批量套用;而"没有就自动生成一份带注释的模板"让第一次使用的人
 * 不必先去翻文档 —— 打开模板,把 true/false 改一改就能跑。
 *
 * <h3>配置文件找在哪儿</h3>
 *
 * <ol>
 *   <li>输入 JAR 旁边:`<输入文件名>.config`(最直观:jar 和配置放一起)</li>
 *   <li>输出目录里:`<输入文件名>.config`</li>
 *   <li>都没有 → 在**输出目录**生成模板并**中止本次打包**</li>
 * </ol>
 *
 * 第 3 条是有意为之:第一次跑时生成模板就退出,让人先看过再执行,
 * 避免"默认值悄悄生效、用户以为是自己配的"。
 *
 * <h3>与 GUI 的关系</h3>
 *
 * 两边共用 {@link PackerPipeline::defaultConfig()},不存在两套默认值。
 * GUI 从控件读值,CLI 从 ini 读值,最后都填进同一个 Config。
 */
namespace CliConfig {

/** 配置文件里允许出现的全部键(生成模板与解析共用,避免两边写岔) */
struct Layout {
    /** 生成一份带注释的模板 */
    static QString templateText(const QString &inputJarName);
};

/**
 * 在输入 JAR 旁边或输出目录里找配置文件。
 * @param foundPath 找到的路径;没找到时为空
 * @return 找到返回 true
 */
bool locate(const QString &inputJar, const QString &outputDir, QString *foundPath);

/** 把模板写到 outputDir/<输入文件名>.config,返回写的路径 */
bool writeTemplate(const QString &inputJar, const QString &outputDir,
                   QString *writtenPath, QString *errorOut);

/**
 * 读取配置并填充 pipelineConfig。
 *
 * @param inputJar 输入 JAR 的绝对路径(会写进 config.inputJar)
 * @param outputDir 输出目录(不存在会被创建)
 * @param errorOut 失败原因
 */
bool load(const QString &configPath, const QString &inputJar,
          const QString &outputDir, PackerPipeline::Config *pipelineConfig,
          QString *errorOut);

} // namespace CliConfig

#endif // CLI_CONFIG_H
