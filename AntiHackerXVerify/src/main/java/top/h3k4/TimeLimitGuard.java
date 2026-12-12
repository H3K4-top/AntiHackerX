/*
 * AntiHackerX 运行时 —— 以 MIT 许可证提供,便于嵌入你自己的程序。
 *
 * SPDX-License-Identifier: MIT
 * 许可证全文见仓库中的 LICENSE。
 */
package top.h3k4;

import java.io.File;
import java.io.RandomAccessFile;

/**
 * 时间限制守卫:到期 / 系统时间被回拨时**拒绝启动**。
 *
 * <h3>为什么"拒绝启动"而不是删文件</h3>
 *
 * <p>删用户自己的程序是不可逆的,误判代价极高(系统时区、启动器临时目录、
 * 虚拟机调试都可能误触发),而且会被杀软直接判为恶意行为。到期后拒绝启动
 * 已经足以达成商业目的,并且可申诉、可恢复。</p>
 *
 * <h3>防回拨:为什么光看系统时钟没用</h3>
 *
 * <p>攻击者最直接的手法就是把系统时间往回调。但**文件的时间戳不会跟着变** ——
 * 这是我们用来交叉校验的锚点:</p>
 *
 * <pre>
 *   正常情况:系统时间  >=  jar 的创建时间 / 修改时间
 *   回拨后  :系统时间  <   jar 的时间戳        → 判定为时钟作弊
 * </pre>
 *
 * <p>同时参考本 JAR 里<strong>最新</strong>的那个条目的时间作为"打包时刻"的下界 ——
 * 加壳产物里的每个条目都是打包时写入的,所以打包时刻必然不晚于它们。</p>
 *
 * <h3>为什么阈值不写成字面量</h3>
 *
 * <p>{@code static final long EXPIRY = 1234567890L} 会被 {@code javap -c}
 * 直接读出来,改两个字节就绕过了。所以到期时间由<b>打包器</b>以字符串形式传入,
 * 而本类会被 native-obfuscator 搬进原生库 —— 想改它得动二进制,不是改常量。</p>
 *
 * <h3>这些检查只能提高成本</h3>
 *
 * <p>能跑代码就能绕过(改 {@code exit}、hook {@code currentTimeMillis}、
 * 直接改 jar 时间戳)。它挡的是"改一下系统时间就能白嫖"这种低成本绕过,
 * 不是有备而来的逆向者。</p>
 */
public final class TimeLimitGuard {

    /** 允许的时钟回拨容差(毫秒)。时区、NTP 校时、文件系统精度都会造成小幅波动。 */
    private static final long CLOCK_TOLERANCE_MS = 24L * 60 * 60 * 1000;

    /** 到期时间(epoch ms),由打包器注入 */
    private static long expiryMillis;

    /**
     * 缓存下来的"打包时刻上界",-1 表示尚未计算。
     *
     * <p>{@link #check()} 会被注入到每个业务类的每个方法开头,一次程序运行里
     * 可能被调用**上万次**。如果每次都去读一遍 ZIP 头,光是 IO 就能把启动和
     * 热路径拖垮 —— 所以只算一次。</p>
     *
     * <p>缓存是安全的:同一个进程运行期间 JAR 内容不会变。即使文件被外部替换,
     * 那些类也已经加载完毕,再读时间戳没有意义。</p>
     */
    private static long cachedArtifactTime = -1;

    /**
     * 已经判定为"通过"的标记。
     *
     * <p>一旦确认合法,后续调用直接返回 —— 避免每毫秒都重新比对时间。
     * 但**到期判定不能缓过这一刻**:如果程序跑过了到期时间,后续调用仍应
     * 被拦下(这正是时间限制的语义)。所以这里只缓存"时钟校验"的结果,
     * 到期判定每次都做(它只是一次 long 比较,便宜)。</p>
     */
    private static boolean clockVerified;

    private TimeLimitGuard() {
    }

    /**
     * 由桥类的静态块调用。
     *
     * @param deadlineEpochMillis 到期时间(epoch 毫秒),0 或负数表示不限制
     */
    public static void arm(long deadlineEpochMillis) {
        expiryMillis = deadlineEpochMillis;
    }

    /**
     * 校验:到期 / 时钟回拨时直接退出。
     *
     * <p>这个方法会被注入到**每个业务类的每个方法开头**,所以必须极轻量:
     * 热路径上通常只是两次 long 比较。</p>
     */
    public static void check() {
        final long now = System.currentTimeMillis();

        // ---- 1. 到期判定(每次都要做,不能缓存)—— 一次比较而已 ----
        if (expiryMillis > 0 && now > expiryMillis) {
            fail("已过期(到期时间 " + format(expiryMillis) + ")");
        }

        // ---- 2. 防回拨:与自身 JAR 的时间戳交叉校验 ----
        // 已确认过就跳过,避免上万次调用重复解析 ZIP
        if (clockVerified) {
            return;
        }
        long artifactTime = cachedArtifactTime;
        if (artifactTime < 0) {
            artifactTime = oldestArtifactTime();
            cachedArtifactTime = artifactTime;
        }
        if (artifactTime > 0 && now < artifactTime - CLOCK_TOLERANCE_MS) {
            fail("系统时间异常(当前 " + format(now) + " 早于程序打包时间 "
                 + format(artifactTime) + ")");
        }
        clockVerified = true;
    }

    /**
     * 取"打包时刻"的**上界**:JAR 里所有条目时间戳中**最晚**的那个。
     *
     * <p>为什么必须是"最晚":防回拨的判定是"系统时间不能早于打包时刻"。
     * 打包是逐个写入条目的,所以最晚的那个恰好在打包结束附近 —— 用它做下界
     * 才不会漏判。</p>
     *
     * <p>⚠️ 这里曾经写成取"最早"(理由是不想让异常时间把阈值抬太高),
     * 结果直接把整个机制变成无效:文件修改时间通常远早于打包时刻,
     * 取最早就等价于"永远拿一个很旧的时间当阈值",回拨一年也检测不到。
     * 实测踩到。</p>
     *
     * <p>取不到(不是从 JAR 启动、或权限不足)时返回 0 —— 此时只做到期判定,
     * 不做回拨判定,避免在打包/调试环境下误杀。</p>
     */
    private static long oldestArtifactTime() {
        final File jar = ownJar();
        if (jar == null || !jar.isFile()) {
            return 0;
        }
        try {
            long latest = 0;

            // 逐条读本地文件头里记录的写入时间,取最晚的一个。
            final long fromEntries = scanZipTimes(jar);
            if (fromEntries > 0) {
                latest = fromEntries;
            }

            // 文件本身的修改时间也参与取最大:解压/复制后它可能更新。
            final long modified = jar.lastModified();
            if (modified > latest) {
                latest = modified;
            }
            return latest;
        } catch (Exception ignored) {
            return 0;
        }
    }

    /**
     * 扫描 ZIP 的"本地文件头",取所有条目时间戳中最小的一个。
     * 只读 4 字节签名 + 时间字段,不做完整解析。
     */
    private static long scanZipTimes(File jar) {
        RandomAccessFile raf = null;
        try {
            raf = new RandomAccessFile(jar, "r");
            final long length = raf.length();
            final byte[] buf = new byte[30];
            long latest = 0;

            // 逐个本地文件头向后扫。条目之间隔着数据,靠"签名命中"前进。
            long pos = 0;
            while (pos + 30 <= length) {
                raf.seek(pos);
                if (raf.read(buf, 0, 4) < 4) {
                    break;
                }
                final int sig = ((buf[0] & 0xFF))
                        | ((buf[1] & 0xFF) << 8)
                        | ((buf[2] & 0xFF) << 16)
                        | ((buf[3] & 0xFF) << 24);
                if (sig != 0x04034b50) {          // "PK\3\4"
                    ++pos;
                    continue;
                }
                raf.seek(pos);
                if (raf.read(buf, 0, 30) < 30) {
                    break;
                }
                // 时间字段在本地文件头的偏移 10..13:
                //   offset 10..11 = 修改时间(DOS time)
                //   offset 12..13 = 修改日期(DOS date)
                final int dosTime = ((buf[10] & 0xFF)) | ((buf[11] & 0xFF) << 8);
                final int dosDate = ((buf[12] & 0xFF)) | ((buf[13] & 0xFF) << 8);
                final long millis = dosToMillis(dosDate, dosTime);
                if (millis > latest) {
                    latest = millis;
                }

                // 前进到下一条:压缩后大小在偏移 18..21,文件名长度 26..27,
                // 扩展字段长度 28..29。
                final long compressed = ((buf[18] & 0xFFL))
                        | ((buf[19] & 0xFFL) << 8)
                        | ((buf[20] & 0xFFL) << 16)
                        | ((buf[21] & 0xFFL) << 24);
                final int nameLen = ((buf[26] & 0xFF)) | ((buf[27] & 0xFF) << 8);
                final int extraLen = ((buf[28] & 0xFF)) | ((buf[29] & 0xFF) << 8);
                if (compressed <= 0) {
                    // 流式写入(ZIP64 / 大小未知)时这里会是 0,不能靠它跳过。
                    // 退化成逐字节搜索签名,慢一点但可靠;时间字段已经读到了。
                    ++pos;
                    continue;
                }
                pos += 30 + nameLen + extraLen + compressed;
            }
            return latest;
        } catch (Exception ignored) {
            return 0;
        } finally {
            if (raf != null) {
                try {
                    raf.close();
                } catch (Exception ignored) {
                }
            }
        }
    }

    /** DOS 日期/时间 → epoch 毫秒。非法值返回 0。 */
    private static long dosToMillis(int date, int time) {
        if (date == 0) {
            return 0;
        }
        final int year = 1980 + ((date >> 9) & 0x7F);
        final int month = (date >> 5) & 0x0F;
        final int day = date & 0x1F;
        final int hour = (time >> 11) & 0x1F;
        final int minute = (time >> 5) & 0x3F;
        final int second = (time & 0x1F) * 2;
        if (month < 1 || month > 12 || day < 1 || day > 31) {
            return 0;
        }
        try {
            final java.util.Calendar cal = java.util.Calendar.getInstance();
            cal.clear();
            cal.set(year, month - 1, day, hour, minute, Math.min(second, 59));
            return cal.getTimeInMillis();
        } catch (Exception ignored) {
            return 0;
        }
    }

    /** 定位本类所在的 JAR。拿不到返回 null。 */
    private static File ownJar() {
        try {
            final java.security.CodeSource source =
                    TimeLimitGuard.class.getProtectionDomain().getCodeSource();
            if (source == null || source.getLocation() == null) {
                return null;
            }
            return new File(source.getLocation().toURI());
        } catch (Exception ignored) {
            return null;
        }
    }

    private static void fail(String reason) {
        // 用 System.out/err 而不是弹窗:服务器等无头环境弹不出来,
        // 而且这里的目标是"明确拒绝启动",不是交互。
        System.err.println("[AntiHackerX] 时间校验失败:" + reason);
        System.err.println("[AntiHackerX] 程序已过期或系统时间异常,拒绝启动。");
        System.err.println("[AntiHackerX] 如确认为误判,请检查系统时间后重试。");
        System.exit(-1);
    }

    private static String format(long epochMillis) {
        try {
            final java.text.SimpleDateFormat f =
                    new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss");
            return f.format(new java.util.Date(epochMillis));
        } catch (Exception ignored) {
            return String.valueOf(epochMillis);
        }
    }

    /** 供打包器/测试使用:返回当前生效的到期时间(0 = 不限) */
    public static long expiry() {
        return expiryMillis;
    }
}
