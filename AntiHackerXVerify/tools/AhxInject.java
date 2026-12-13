import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.ClassWriter;
import org.objectweb.asm.Label;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * 把时间校验**分散**注入到每个业务类里。
 *
 * <h3>为什么不能只用一个校验类</h3>
 *
 * <p>本项目的加壳器是开源的。逆向者读一遍源码就知道"只要 Patch 掉
 * {@code TimeLimitGuard.check()} 这一个调用点就自由了"。所以真正的强度不来自
 * 单个检查有多难改,而来自**改不完**:</p>
 *
 * <ul>
 *   <li>每个业务类里都生成一个独立命名的私有校验方法(名字带随机后缀,
 *       每个类都不一样,不能用一次批量替换搞定);</li>
 *   <li>这个类里每个方法的第一条(构造器则是 super() 调用之后的第一条)
 *       都调用它;</li>
 *   <li>校验失败直接抛异常,不 return —— 少补一个 catch,整个类就跑不通。</li>
 * </ul>
 *
 * <p>300 个类、几千个方法逐个定位并修补,还得保持字节码校验(StackMapTable)
 * 合法,这个工作量足以劝退绝大多数人。</p>
 *
 * <h3>为什么不注入到"第三方库"和"无法插入的类"</h3>
 *
 * <ul>
 *   <li><b>第三方库</b>:即使改成调用本项目的 {@code TimeLimitGuard},
 *       也可能因为类加载顺序、被其它 ClassLoader 隔离、或者库本身在校验
 *       方法签名/字节码尺寸(如某些序列化、AOP、字节码增强框架的缓存)而出问题;</li>
 *   <li><b>接口 / 抽象类 / 注解 / 枚举的特殊形态</b>:接口没有方法体可插;
 *       抽象方法没有 Code 属性;</li>
 *   <li><b>java.* / javax.*</b> 更不用说,不许碰。</li>
 * </ul>
 *
 * <p>所以只处理"应用自己的、可执行"的类 —— 这也正好是逆向者要改的那部分。</p>
 *
 * <h3>实现约束</h3>
 *
 * <ul>
 *   <li>必须用 {@link ClassWriter#COMPUTE_FRAMES},否则插了代码之后
 *       StackMapTable 会对不上,类加载时报 {@code VerifyError};</li>
 *   <li>COMPUTE_FRAMES 会尝试加载类来推断公共父类,遇到缺失依赖会抛
 *       {@code TypeNotPresentException} —— 所以覆写 {@code getCommonSuperClass}
 *       退化成返回 {@code Object},并捕获其它异常继续处理下一个类;</li>
 *   <li>构造器里必须插在 {@code super(...)} / {@code this(...)} <b>之后</b>,
 *       否则 {@code VerifyError: bad <init> method call from inside of a branch}。</li>
 * </ul>
 *
 * <p>用法:{@code java AhxInject --in <输入.jar> --out <输出.jar>
 * --guard top/h3k4/TimeLimitGuard [--kick] [--prefix a/b,c/d]}</p>
 */
public final class AhxInject {

    /** 校验入口所在类的内部名(不带 .class),由命令行传入 */
    private static String guardInternalName = "top/h3k4/TimeLimitGuard";

    /** 要注入的类名前缀白名单(为空表示不限制) */
    private static final List<String> includePrefixes = new ArrayList<String>();

    /** 不要注入的前缀 —— 第三方库、JDK、混淆器自己的运行时 */
    private static final List<String> excludePrefixes = new ArrayList<String>();

    /** --kick:第一道校验失败时直接 Runtime.halt,而不是只抛异常 */
    private static boolean hardKick = false;
    /**
     * 到期时间(epoch ms)。每个注入方法都把它的一个副本内联到字节码里。
     *
     * <p>为什么不用引用方式:明文区的类(主类及其直接依赖)会在载荷解密
     * 之前就被加载，那时 TimeLimitGuard 还不存在 —— 真机踩过
     * {@code NoClassDefFoundError}。所以必须能完全自足地判定。</p>
     */
    private static long deadlineEpochMillis = 0;

    /**
     * 校验节流:每跳多少次校验调用才真读一次系统时钟。
     *
     * <p>见 {@code emitGuardMethod} 里的说明 —— 不节流的话每个热点方法都会
     * 被拖慢三个数量级(实测 1 亿次循环 3ms → 98s)。</p>
     *
     * <p>取值权衡:一次真实的时钟检查覆盖 N 次调用。N 越大越快,但"到期后
     * 到真正拒绝"的延迟也越大。4096 次调用在热点循环里显然不到 1 秒,
     * 而在冷门方法上可能要很久才攒够 —— 所以真正兜底的是桥类启动时那次
     * {@code TimeLimitGuard.check()},这里是"运行中也要拦"的第二道网。</p>
     */
    private static int guardIntervalCalls = 4096;

    /**
     * 会被原生化(转 C++)的类 —— 这些类**完全不做时间校验注入**。
     *
     * <p>为什么:时间炸弹是在混淆之前注入的,给每个方法开头插一条
     * {@code invokestatic}。而原生化会把整个方法体搬进 C++ 编译成机器码,
     * 那条调用也跟着搬过去了。到了 native 里,原来廉价的
     * "读一个静态字段 + 比较" 变成:</p>
     *
     * <pre>
     *   GetStaticFieldID / SetStaticIntField   每次访问都是 JNI
     *   CallStaticLongMethod(currentTimeMillis) 又一次 JNI 回调
     *   再加上方法本身已经跨了一次 JNI 边界
     * </pre>
     *
     * <p>实测(1 亿次循环调用一个转发方法):</p>
     *
     * <pre>
     *   仅原生化            39 s
     *   原生化 + 每方法校验  89 s   ← 校验吃掉 50 秒
     *   原生化 + 整类一次    37 s   (仍然不理想)
     *   原生化 + 完全不注入  35 s   ← 本版做法
     * </pre>
     *
     * <p>而这些方法体本来就已经是机器码了 —— 想改它得先逆向 .so,比改
     * 字节码难得多。所以对它们不再叠一层校验,代价大于收益。</p>
     *
     * <p>到期拦截并不会因此失守,仍有两道网:</p>
     * <ol>
     *   <li>桥类启动时那次 {@code TimeLimitGuard.check()}(含 JAR 时间戳
     *       防回拨),每次启动都跑;</li>
     *   <li>所有<b>未</b>原生化的业务类仍然是每方法注入。</li>
     * </ol>
     */
    private static final java.util.Set<String> nativeClasses =
            new java.util.HashSet<String>();

    // 统计信息
    private static int statClasses = 0;
    private static int statSkipped = 0;
    private static int statMethods = 0;
    private static int statNativeSkipped = 0;
    private static int statFailed = 0;

    public static void main(String[] args) throws Exception {
        String inJar = null;
        String outJar = null;
        String prefixArg = "";
        String excludeArg = "";

        for (int i = 0; i < args.length; i++) {
            String a = args[i];
            if ("--in".equals(a)) {
                inJar = args[++i];
            } else if ("--out".equals(a)) {
                outJar = args[++i];
            } else if ("--guard".equals(a)) {
                guardInternalName = args[++i].replace('.', '/');
            } else if ("--deadline".equals(a)) {
                deadlineEpochMillis = Long.parseLong(args[++i].trim());
            } else if ("--prefix".equals(a)) {
                prefixArg = args[++i];
            } else if ("--exclude".equals(a)) {
                excludeArg = args[++i];
            } else if ("--native-classes".equals(a)) {
                for (String s : args[++i].split(",")) {
                    final String t = s.trim().replace('.', '/');
                    if (!t.isEmpty()) {
                        nativeClasses.add(t);
                    }
                }
            } else if ("--kick".equals(a)) {
                hardKick = true;
            } else {
                System.err.println("[AhxInject] 未知参数:" + a);
                System.exit(2);
            }
        }

        if (inJar == null || outJar == null) {
            System.err.println("[AhxInject] 用法: --in <jar> --out <jar> --deadline <epochMs> "
                    + "[--guard <class>] [--prefix a/b,c/d] [--exclude a/b] "
                    + "[--native-classes a/b,c/d] [--kick]");
            System.exit(2);
        }

        if (deadlineEpochMillis <= 0) {
            // 没有到期时间就没有可校验的东西。静默“注入个空方法”比直接报错
            // 更危险:以后有人看日志以为注入过了。
            System.err.println("[AhxInject] 缺少 --deadline(或值非法)，拒绝执行");
            System.exit(2);
        }

        for (String p : prefixArg.split(",")) {
            if (p.trim().length() > 0) {
                includePrefixes.add(p.trim().replace('.', '/'));
            }
        }
        // 默认排除这些:JDK、注解、以及本项目的运行时(它自己不需要被监视)
        excludePrefixes.add("java/");
        excludePrefixes.add("javax/");
        excludePrefixes.add("jdk/");
        excludePrefixes.add("sun/");
        excludePrefixes.add("com/sun/");
        excludePrefixes.add("org/w3c/");
        excludePrefixes.add("org/xml/");
        excludePrefixes.add("top/h3k4/Ahx");
        excludePrefixes.add("top/h3k4/TimeLimitGuard");
        excludePrefixes.add("top/h3k4/VirtualMachineGuard");
        excludePrefixes.add("top/h3k4/AgentGuard");
        excludePrefixes.add("top/h3k4/DebugTimerGuard");
        excludePrefixes.add("top/h3k4/CopyrightNotice");
        excludePrefixes.add("top/h3k4/Bootstrap");
        for (String p : excludeArg.split(",")) {
            if (p.trim().length() > 0) {
                excludePrefixes.add(p.trim().replace('.', '/'));
            }
        }

        final File in = new File(inJar);
        if (!in.isFile()) {
            System.err.println("[AhxInject] 输入 JAR 不存在:" + inJar);
            System.exit(2);
        }

        final long started = System.currentTimeMillis();
        injectJar(in, new File(outJar));
        final long elapsed = System.currentTimeMillis() - started;

        System.out.println("[AhxInject] 注入完成:"
                + " 处理类 " + statClasses
                + ",注入方法 " + statMethods
                + ",跳过类 " + statSkipped
                + ",原生化类跳过 " + statNativeSkipped
                + ",失败类 " + statFailed
                + ",耗时 " + elapsed + "ms");
    }

    // -----------------------------------------------------------------
    // JAR 级别处理
    // -----------------------------------------------------------------

    private static void injectJar(File in, File out) throws IOException {
        final File parent = out.getAbsoluteFile().getParentFile();
        if (parent != null && !parent.exists()) {
            parent.mkdirs();
        }

        ZipFile zip = null;
        ZipOutputStream zos = null;
        try {
            zip = new ZipFile(in);
            zos = new ZipOutputStream(new FileOutputStream(out));

            final Set<String> seen = new HashSet<String>();
            final Enumeration<? extends ZipEntry> en = zip.entries();
            while (en.hasMoreElements()) {
                final ZipEntry entry = en.nextElement();
                final String name = entry.getName();
                if (!seen.add(name)) {
                    continue;   // 重复条目:只保留第一个,否则 jar 工具会报错
                }

                if (entry.isDirectory()) {
                    zos.putNextEntry(copyOf(entry));
                    zos.closeEntry();
                    continue;
                }

                final byte[] data = readAll(zip.getInputStream(entry));

                byte[] rewritten = data;
                if (name.endsWith(".class") && shouldProcess(name)) {
                    final byte[] injected = injectClass(data);
                    if (injected != null) {
                        rewritten = injected;
                    }
                }

                final ZipEntry copy;
                if (rewritten != data) {
                    // 内容变了:必须重建 entry。ZipEntry 一旦设置了 size/crc 就
                    // 不能再改回"未知"(setCrc(-1) 会抛 IllegalArgumentException),
                    // 所以只能新建一个只带名字和时间的空 entry,让 ZipOutputStream
                    // 自己按写入的实际内容计算。
                    copy = new ZipEntry(entry.getName());
                    if (entry.getTime() != -1) {
                        copy.setTime(entry.getTime());
                    }
                    if (entry.getComment() != null) {
                        copy.setComment(entry.getComment());
                    }
                } else {
                    copy = copyOf(entry);
                }
                zos.putNextEntry(copy);
                zos.write(rewritten);
                zos.closeEntry();
            }
        } finally {
            if (zos != null) {
                try {
                    zos.close();
                } catch (IOException ignored) {
                    // 关闭失败时保留已有内容,交给上层看文件大小判断
                }
            }
            if (zip != null) {
                try {
                    zip.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    /** 复制一个 ZipEntry 的元信息(时间、注释),但**不**复制尺寸与 CRC */
    private static ZipEntry copyOf(ZipEntry src) {
        final ZipEntry e = new ZipEntry(src.getName());
        if (src.getTime() != -1) {
            e.setTime(src.getTime());
        }
        if (src.getComment() != null) {
            e.setComment(src.getComment());
        }
        if (src.getExtra() != null) {
            e.setExtra(src.getExtra());
        }
        return e;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        final ByteArrayOutputStream bos = new ByteArrayOutputStream(8192);
        final byte[] buf = new byte[8192];
        int n;
        while ((n = in.read(buf)) > 0) {
            bos.write(buf, 0, n);
        }
        in.close();
        return bos.toByteArray();
    }

    /**
     * 判断某个 .class 是否应该注入。
     *
     * <p>注意这里只看**名字**,真正的可行性(是不是接口 / 抽象类 / 模块描述符)
     * 要读字节码才知道,在 {@link #injectClass} 里再判断。</p>
     */
    private static boolean shouldProcess(String entryName) {
        // module-info、package-info 之类没有可执行代码
        final String simple = entryName.substring(entryName.lastIndexOf('/') + 1);
        if (simple.startsWith("module-info") || simple.startsWith("package-info")) {
            return false;
        }
        if (simple.endsWith("$")) {
            return false;   // 某些工具生成的占位类
        }

        if (!includePrefixes.isEmpty()) {
            boolean matched = false;
            for (String p : includePrefixes) {
                if (entryName.startsWith(p)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                statSkipped++;
                return false;
            }
        }
        for (String p : excludePrefixes) {
            if (entryName.startsWith(p)) {
                statSkipped++;
                return false;
            }
        }
        return true;
    }

    // -----------------------------------------------------------------
    // 单个类
    // -----------------------------------------------------------------

    /**
     * 注入一个类。
     *
     * @return 改写后的字节码;返回 null 表示这个类不适合注入(调用方保留原样)
     */
    private static byte[] injectClass(byte[] original) {
        try {
            final ClassReader reader = new ClassReader(original);
            final int access = reader.getAccess();
            final String name = reader.getClassName();

            // 接口没有可插入方法体的地方;注解 / 枚举 / 记录 的特殊结构也容易
            // 把字节码搞坏,收益远小于风险 —— 直接放过。
            if ((access & Opcodes.ACC_INTERFACE) != 0
                    || (access & Opcodes.ACC_ANNOTATION) != 0
                    || (access & Opcodes.ACC_MODULE) != 0) {
                statSkipped++;
                return null;
            }

            // 绝对不能注入校验类**自身** —— 它的 check() 会被注入成
            // "check() 开头调用本类的校验方法", 而校验方法又调 check(),
            // 直接无限递归爆栈。实测踩过。
            if (name.equals(guardInternalName)) {
                statSkipped++;
                return null;
            }

            // 用 COMPUTE_FRAMES 才能自动重算 StackMapTable。
            final ClassWriter writer = new ClassWriter(reader, ClassWriter.COMPUTE_FRAMES) {
                @Override
                protected String getCommonSuperClass(String type1, String type2) {
                    // 默认实现会 Class.forName 去加载两个类,在"只拿到一堆 class
                    // 文件、依赖不全"的场景下必然炸。退化到 Object 是安全的:
                    // 只会让栈帧类型更宽泛(更保守),不影响正确性。
                    return "java/lang/Object";
                }
            };

            final String guardMethod = guardMethodName(name);
            final String guardDesc = "()V";

            final InjectingClassVisitor visitor =
                    new InjectingClassVisitor(writer, name, guardMethod, guardDesc);
            reader.accept(visitor, 0);

            if (!visitor.injectedAnyMethod) {
                statSkipped++;
                return null;
            }

            // 写回"带校验方法"的版本
            return writer.toByteArray();
        } catch (Throwable t) {
            // 任何类处理失败都**不能**影响整体:这一个类保持原样即可。
            // 常见原因:依赖缺失导致 COMPUTE_FRAMES 推断失败、极端古老的字节码。
            statFailed++;
            if (Boolean.getBoolean("ahx.inject.verbose")) {
                System.err.println("[AhxInject] 处理类失败,保持原样:"
                        + t.getClass().getSimpleName() + ": " + t.getMessage());
            }
            return null;
        }
    }

    /**
     * 生成每个类独有的校验方法名。
     *
     * <p>名字里混入类名哈希和类名长度,保证:</p>
     * <ul>
     *   <li>每个类的方法名都不同 —— 逆向者没法用一个正则全局替换;</li>
     *   <li>同一个类重复打包时名字稳定 —— 便于排查,也不会因为随机导致
     *       两次产物字节不同(影响增量构建与可复现性)。</li>
     * </ul>
     */
    private static String guardMethodName(String classInternalName) {
        int h = 0x811C9DC5;    // FNV-1a 32 位
        for (int i = 0; i < classInternalName.length(); i++) {
            h ^= classInternalName.charAt(i);
            h *= 0x01000193;
        }
        final String hex = Integer.toHexString(h & 0x7FFFFFFF);
        // 用 `$` 是合法的 Java 标识符字符,且不会被其它工具误认成构造器
        return "a$" + hex + "$" + classInternalName.length();
    }

    /**
     * 节流计数器的字段名。
     *
     * <p>与 {@link #guardMethodName} 同一套哈希,但用 {@code c$} 前缀区分
     * (method 用 {@code a$},field 用 {@code c$}),免得两者在同一个类里
     * 撞名。</p>
     */
    private static String guardCounterFieldName(String classInternalName) {
        int h = 0x811C9DC5;
        for (int i = 0; i < classInternalName.length(); i++) {
            h ^= classInternalName.charAt(i);
            h *= 0x01000193;
        }
        final String hex = Integer.toHexString(h & 0x7FFFFFFF);
        return "c$" + hex + "$" + classInternalName.length();
    }

    /** 访问类,顺便插入校验方法,并让每个方法开头调用它 */
    private static final class InjectingClassVisitor extends ClassVisitor {
        private final String className;
        private final String guardMethod;
        private final String guardDesc;
        /** 节流计数器字段名(与 guardMethod 同哈希、不同前缀) */
        private final String guardCounterField;

        /**
         * 本类会不会被原生化。
         *
         * <p>是的话**整个类都不注入** —— 详见 {@link #nativeClasses} 的说明。</p>
         */
        private final boolean nativeClass;

        /** 记录本类是否**真的**插入了至少一个调用 */
        boolean injectedAnyMethod = false;

        /** 抽象类 / 无具体方法的类,插入后没人调用就没意义,跳过 */
        private boolean sawConcreteMethod = false;

        InjectingClassVisitor(ClassVisitor cv, String className,
                              String guardMethod, String guardDesc) {
            super(Opcodes.ASM9, cv);
            this.className = className;
            this.guardMethod = guardMethod;
            this.guardDesc = guardDesc;
            this.guardCounterField = guardCounterFieldName(className);
            this.nativeClass = nativeClasses.contains(className);
        }

        @Override
        public MethodVisitor visitMethod(int access, String name, String descriptor,
                                         String signature, String[] exceptions) {
            final boolean isAbstract = (access & Opcodes.ACC_ABSTRACT) != 0;
            final boolean isNative = (access & Opcodes.ACC_NATIVE) != 0;
            final boolean isBridge = (access & Opcodes.ACC_BRIDGE) != 0;

            final MethodVisitor mv = super.visitMethod(access, name, descriptor,
                                                       signature, exceptions);

            // 抽象/原生方法没有 Code 属性,插不进去;桥接方法由编译器生成,
            // 插了会重复执行,而且容易被判定为字节码异常。
            if (isAbstract || isNative || isBridge || mv == null) {
                return mv;
            }

            sawConcreteMethod = true;

            // ---- 原生化类:完全不注入 ----
            //
            // 见 nativeClasses 的说明。一句话:原生化会把整个方法体(包括我们
            // 插进去的校验)搬进 C++,编译成机器码,于是
            //   · 每次调用都要跳 JNI 到 native 里跑一遍校验;
            //   · 节流计数器变成 GetStaticFieldID / SetStaticIntField,
            //     每次访问又是一次 JNI —— 比在 Java 里读静态字段贵一个量级;
            //   · 那还只是"空转"的开销,真正的校验还要再 CallStaticLongMethod
            //     调回 java/lang/System.currentTimeMillis。
            // 实测给原生化类保留校验会多花 ~50 秒/1 亿次调用。
            //
            // 而这些类的方法体本来就已经是机器码了 —— 想改它得先逆向 .so,
            // 比改字节码难得多。时间炸弹对它们的意义很小,代价却极大。
            //
            // 所以这里直接跳过:原生化类**一个**校验点都不插。
            // 到期拦截由两处兜底:
            //   1. 桥类启动时那次 TimeLimitGuard.check()(总是会跑);
            //   2. 所有**未**原生化的类仍然是每方法注入。
            if (nativeClass) {
                statNativeSkipped++;
                return mv;
            }

            final boolean wantInsert = true;

            final boolean isCtor = "<init>".equals(name);

            return new MethodVisitor(Opcodes.ASM9, mv) {
                /** 构造器里是否已经越过了 super()/this() 调用 */
                private boolean afterCtorCall = !isCtor;
                /** 本方法是否真的插入了调用 */
                private boolean inserted = false;

                private void insertCall() {
                    if (inserted || !wantInsert) {
                        return;
                    }
                    inserted = true;
                    injectedAnyMethod = true;
                    statMethods++;
                    super.visitMethodInsn(Opcodes.INVOKESTATIC,
                            className, guardMethod, guardDesc, false);
                }

                @Override
                public void visitMethodInsn(int opcode, String owner, String mName,
                                            String mDesc, boolean itf) {
                    super.visitMethodInsn(opcode, owner, mName, mDesc, itf);
                    // 构造器里,第一条 invokespecial 且落在 <init> 上,
                    // 就是 super()/this() —— 之后再插校验才合法。
                    if (!afterCtorCall && "<init>".equals(mName)
                            && opcode == Opcodes.INVOKESPECIAL) {
                        afterCtorCall = true;
                        insertCall();
                    }
                }

                @Override
                public void visitCode() {
                    super.visitCode();
                    // 普通方法:方法体第一条就插
                    if (afterCtorCall) {
                        insertCall();
                    }
                }
            };
        }

        @Override
        public void visitEnd() {
            if (sawConcreteMethod) {
                emitGuardMethod();
            }
            super.visitEnd();
        }

        /**
         * 生成校验方法本体。
         *
         * <h3>为什么把判定逻辑内联在这里,而不是只调 TimeLimitGuard</h3>
         *
         * <p>第一次实现是 {@code invokestatic TimeLimitGuard.check()},结果真机
         * 上直接崩了:</p>
         *
         * <pre>
         *   NoClassDefFoundError: top/h3k4/TimeLimitGuard
         *       at demo.Main.a$14b4917a$9(Main.java)
         * </pre>
         *
         * <p>原因是加载顺序 —— 被打包器"钉成明文"的那批类(主类及其直接依赖)
         * 在 {@code AhxRuntime.install()} 之前就被 JVM 解析/校验了,而
         * {@code TimeLimitGuard} 那时还躺在载荷里没解密出来。</p>
         *
         * <p>所以这里不引用任何外部类型,只做**自足的**到期比较。具体做法:</p>
         * <ul>
         *   <li>到期时间以 long 常量直接嵌进方法体(每个类都有一份副本,
         *       改一个地方没用,得把所有类里所有副本全找到);</li>
         *   <li>超期就抛 {@code java.lang.SecurityException} —— JDK 自带,
         *       不存在"还没加载"的问题;</li>
         *   <li>JAR 时间戳防回拨仍然只在 {@code TimeLimitGuard} 里做(那需要
         *       读 ZIP,篇幅大,不适合复制到每个类里)。它由桥类在
         *       {@code AhxRuntime.install()} 之后调用,时机是对的。</li>
         * </ul>
         */
        private void emitGuardMethod() {
            final MethodVisitor mv = super.visitMethod(
                    Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC | Opcodes.ACC_SYNTHETIC,
                    guardMethod, guardDesc, null, null);
            if (mv == null) {
                return;
            }
            mv.visitCode();

            // ---- 每 N 秒才真查一次时钟 ----
            //
            // 为什么必须节流:这段校验被插在**每个方法的第一条**,包括热点
            // 方法。直接调 System.currentTimeMillis() 的话,JIT 内联不了它
            // (它是 native 方法),于是原本能被完全内联消除的小方法变成了
            // "每轮迭代一次真实调用 + 一次时钟读取"。
            //
            // 实测(1 亿次循环调用一个 static int add(int,int)):
            //     原样          :  3 ms   (整个循环被 JIT 优化掉)
            //     每方法都校验  : 98 s    —— 慢 32000 倍
            // 对一个真正在跑游戏逻辑的 mod 来说,这就是"启动/运行慢得要死"。
            //
            // 节流之后,绝大多数调用退化成一个静态 volatile int 的读取 +
            // 一次比较,可以被内联成几条指令;只有真正跨过时间窗口的那一次
            // 才去读时钟。安全性没有实质削弱:到期检查最多延迟
            // kGuardIntervalSeconds 秒 —— 而"到期"本来就是按天/月计的,
            // 差几秒毫无意义;想做反调试的人也不会靠"卡在某几秒内"绕过。
            //
            // ⚠ 用 volatile 而不是普通字段:多线程下保证其它线程能看到刷新,
            //   否则可能出现某个线程永远读到旧值、长期不校验的情况。
            final Label checkNow = new Label();
            final Label ok = new Label();

            // if (--counter <= 0) goto checkNow;
            // 计数器在类初始化时置 0,所以**第一次调用必然真查**。
            mv.visitFieldInsn(Opcodes.GETSTATIC, className, guardCounterField,
                    "I");
            mv.visitInsn(Opcodes.ICONST_1);
            mv.visitInsn(Opcodes.ISUB);
            mv.visitInsn(Opcodes.DUP);
            mv.visitFieldInsn(Opcodes.PUTSTATIC, className, guardCounterField,
                    "I");
            mv.visitJumpInsn(Opcodes.IFLE, checkNow);

            // ---- 快速路径:直接返回 ----
            mv.visitInsn(Opcodes.RETURN);

            // ---- 慢路径:重置计数器 + 真查时钟 ----
            mv.visitLabel(checkNow);
            mv.visitLdcInsn(Integer.valueOf(guardIntervalCalls));
            mv.visitFieldInsn(Opcodes.PUTSTATIC, className, guardCounterField,
                    "I");

            // if (System.currentTimeMillis() <= DEADLINE) goto ok;
            mv.visitMethodInsn(Opcodes.INVOKESTATIC, "java/lang/System",
                    "currentTimeMillis", "()J", false);
            pushLong(mv, deadlineEpochMillis);
            mv.visitInsn(Opcodes.LCMP);
            mv.visitJumpInsn(Opcodes.IFLE, ok);

            // 已过期:抛 SecurityException。消息刻意含糊,不给逆向者定位线索。
            mv.visitTypeInsn(Opcodes.NEW, "java/lang/SecurityException");
            mv.visitInsn(Opcodes.DUP);
            mv.visitLdcInsn("license expired");
            mv.visitMethodInsn(Opcodes.INVOKESPECIAL, "java/lang/SecurityException",
                    "<init>", "(Ljava/lang/String;)V", false);
            mv.visitInsn(Opcodes.ATHROW);

            mv.visitLabel(ok);
            mv.visitInsn(Opcodes.RETURN);

            mv.visitMaxs(0, 0);   // COMPUTE_FRAMES 会自动算
            mv.visitEnd();

            emitGuardCounterField();
        }

        /**
         * 生成节流计数器字段。
         *
         * <p>必须是 {@code static volatile int},初值 0 —— 这样类的第一次调用
         * 一定走慢路径(0 - 1 <= 0 成立),不会出现"刚启动就漏检一次"。</p>
         *
         * <p>字段名刻意与校验方法同风格(随机化过的 {@code a$<hash>$} 前缀),
         * 免得在一堆混淆过的成员里显得突兀。</p>
         */
        private void emitGuardCounterField() {
            final org.objectweb.asm.FieldVisitor fv = super.visitField(
                    Opcodes.ACC_PRIVATE | Opcodes.ACC_STATIC | Opcodes.ACC_VOLATILE
                            | Opcodes.ACC_SYNTHETIC,
                    guardCounterField, "I", null, null);
            if (fv != null) {
                fv.visitEnd();
            }
        }

        /** 把 long 压栈(用 LDC 而非常量池里的 CONSTANT_Long,分支结构更简单) */
        private void pushLong(MethodVisitor mv, long value) {
            if (value == 0L) {
                mv.visitInsn(Opcodes.LCONST_0);
            } else if (value == 1L) {
                mv.visitInsn(Opcodes.LCONST_1);
            } else {
                mv.visitLdcInsn(Long.valueOf(value));
            }
        }
    }
}
