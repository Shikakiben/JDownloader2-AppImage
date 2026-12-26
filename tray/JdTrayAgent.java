package jdtray;

import java.awt.Dimension;
import java.awt.EventQueue;
import java.awt.SystemTray;
import java.awt.TrayIcon;
import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.Instrumentation;
import java.security.ProtectionDomain;

import org.objectweb.asm.ClassReader;
import org.objectweb.asm.ClassVisitor;
import org.objectweb.asm.ClassWriter;
import org.objectweb.asm.MethodVisitor;
import org.objectweb.asm.Opcodes;

/**
 * Java agent that suppresses JDownloader's legacy AWT/XEmbed tray icon while
 * keeping JDownloader's TrayExtension logic (close-to-tray, minimize-to-tray,
 * start minimized, ...) active. The visible tray is provided by jd-tray
 * (StatusNotifierItem/AppIndicator) instead.
 */
public final class JdTrayAgent {
    private static final TrayIcon[] FAKE_ICONS = new TrayIcon[1];
    private static volatile boolean transformedTrayClass;
    private static volatile boolean transformedJdGuiClass;

    private JdTrayAgent() {
    }

    public static void premain(String args, Instrumentation inst) {
        inst.addTransformer(new TrayTransformer(), false);

        // Safety net: if JDownloader changes its class names/methods and the
        // bytecode transformation above is not applied, remove any AWT tray
        // icon that still gets registered.
        Thread fallback = new Thread(JdTrayAgent::fallbackLoop, "jd-tray-block");
        fallback.setDaemon(true);
        fallback.start();
    }

    private static void fallbackLoop() {
        try {
            Thread.sleep(8000L);
        } catch (InterruptedException e) {
            return;
        }
        if (transformedTrayClass && transformedJdGuiClass) {
            return;
        }
        for (;;) {
            EventQueue.invokeLater(() -> {
                try {
                    if (SystemTray.isSupported()) {
                        SystemTray tray = SystemTray.getSystemTray();
                        for (TrayIcon icon : tray.getTrayIcons()) {
                            tray.remove(icon);
                        }
                    }
                } catch (Throwable ignored) {
                }
            });
            try {
                Thread.sleep(250L);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    // Called from transformed JDownloader bytecode.
    public static SystemTray safeSystemTray() {
        try {
            return SystemTray.isSupported() ? SystemTray.getSystemTray() : null;
        } catch (Throwable t) {
            return null;
        }
    }

    // Called from transformed JDownloader bytecode.
    public static Dimension trayIconSize(SystemTray tray) {
        try {
            if (tray != null) {
                return tray.getTrayIconSize();
            }
        } catch (Throwable ignored) {
        }
        return new Dimension(24, 24);
    }

    // Called from transformed JDownloader bytecode: the TrayIcon object is
    // still created by JDownloader but never added to the native system tray.
    public static void skipAdd(SystemTray tray, TrayIcon icon) {
    }

    // Called from transformed JDownloader bytecode.
    public static boolean skipRemove(SystemTray tray, TrayIcon icon) {
        return false;
    }

    // Called from transformed JDownloader bytecode: makes JDownloader believe
    // its tray icon still exists so its restore loop does not restart it.
    public static TrayIcon[] fakeTrayIcons(SystemTray tray) {
        return FAKE_ICONS;
    }

    // Called from transformed JDownloader bytecode (TrayConfigPanel): greys
    // out the tray options that the external AppIndicator tray does not
    // implement. onMinimizeAction TO_TRAY is also disabled because of the
    // native minimize-to-tray bug on Linux (forced to TO_TASKBAR in config).
    public static void disableUnsupportedOptions(Object panel) {
        if (panel == null) {
            return;
        }
        try {
            java.lang.reflect.Field pairsField = null;
            Class<?> cls = panel.getClass();
            while (cls != null && pairsField == null) {
                try {
                    pairsField = cls.getDeclaredField("pairs");
                } catch (NoSuchFieldException e) {
                    cls = cls.getSuperclass();
                }
            }
            if (pairsField == null) {
                return;
            }
            pairsField.setAccessible(true);
            Object value = pairsField.get(panel);
            if (!(value instanceof java.util.List)) {
                return;
            }
            java.util.List<?> pairs = (java.util.List<?>) value;
            // Order of addPair() calls in TrayConfigPanel:
            // 0 OnCloseAction, 1 OnMinimizeAction, 2 StartMinimized,
            // 3 single click, 4 tooltip, 5 clipboard indicator,
            // 6 hide if frame visible, 7 password protection.
            // Single click is supported: jd-tray implements it on the SNI
            // Activate event (double-click on GNOME, single-click on hosts
            // that send Activate directly).
            boolean[] disabled = { false, true, false, false, false, false, false, false };
            String tip = "Option non applicable avec la barre de notification AppIndicator";
            for (int i = 0; i < pairs.size() && i < disabled.length; i++) {
                if (!disabled[i]) {
                    continue;
                }
                Object pair = pairs.get(i);
                try {
                    java.lang.reflect.Method setEnabled = pair.getClass().getMethod("setEnabled", boolean.class);
                    setEnabled.invoke(pair, false);
                } catch (Throwable ignored) {
                }
                try {
                    java.lang.reflect.Method setToolTip = pair.getClass().getMethod("setToolTipText", String.class);
                    setToolTip.invoke(pair, tip);
                } catch (Throwable ignored) {
                }
                try {
                    java.lang.reflect.Method getLabel = pair.getClass().getMethod("getLabel");
                    Object label = getLabel.invoke(pair);
                    if (label instanceof javax.swing.JComponent) {
                        ((javax.swing.JComponent) label).setToolTipText(tip);
                    }
                } catch (Throwable ignored) {
                }
                try {
                    java.lang.reflect.Method getComponent = pair.getClass().getMethod("getComponent");
                    Object comp = getComponent.invoke(pair);
                    if (comp instanceof javax.swing.JComponent) {
                        ((javax.swing.JComponent) comp).setToolTipText(tip);
                    }
                } catch (Throwable ignored) {
                }
            }
        } catch (Throwable t) {
            t.printStackTrace();
        }
    }

    private static final class TrayTransformer implements ClassFileTransformer {
        @Override
        public byte[] transform(ClassLoader loader, String className, Class<?> classBeingRedefined,
                ProtectionDomain protectionDomain, byte[] classfileBuffer) {
            if (className == null) {
                return null;
            }
            boolean isTrayClass = "org/jdownloader/gui/jdtrayicon/TrayExtension".equals(className)
                    || className.startsWith("org/jdownloader/gui/jdtrayicon/TrayExtension$");
            boolean isJdGuiClass = "jd/gui/swing/jdgui/JDGui".equals(className)
                    || className.startsWith("jd/gui/swing/jdgui/JDGui$");
            boolean isTrayPanelClass = "org/jdownloader/gui/jdtrayicon/TrayConfigPanel".equals(className);
            if (!isTrayClass && !isJdGuiClass && !isTrayPanelClass) {
                return null;
            }
            try {
                ClassReader reader = new ClassReader(classfileBuffer);
                ClassWriter writer = new ClassWriter(reader, 0);
                ClassVisitor visitor = new ClassVisitor(Opcodes.ASM9, writer) {
                    @Override
                    public MethodVisitor visitMethod(int access, String name, String descriptor,
                            String signature, String[] exceptions) {
                        MethodVisitor mv = super.visitMethod(access, name, descriptor, signature, exceptions);
                        boolean isTrayPanelInit = "org/jdownloader/gui/jdtrayicon/TrayConfigPanel".equals(className)
                                && "<init>".equals(name);
                        if (isTrayPanelInit) {
                            return new MethodVisitor(Opcodes.ASM9, mv) {
                                @Override
                                public void visitInsn(int opcode) {
                                    if (opcode == Opcodes.RETURN) {
                                        super.visitVarInsn(Opcodes.ALOAD, 0);
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "jdtray/JdTrayAgent",
                                                "disableUnsupportedOptions", "(Ljava/lang/Object;)V", false);
                                    }
                                    super.visitInsn(opcode);
                                }
                            };
                        }
                        return new MethodVisitor(Opcodes.ASM9, mv) {
                            @Override
                            public void visitMethodInsn(int opcode, String owner, String mname, String mdesc,
                                    boolean isInterface) {
                                if ("java/awt/SystemTray".equals(owner)) {
                                    if ("isSupported".equals(mname) && "()Z".equals(mdesc)) {
                                        super.visitInsn(Opcodes.ICONST_1);
                                        return;
                                    }
                                    if ("getSystemTray".equals(mname)
                                            && "()Ljava/awt/SystemTray;".equals(mdesc)) {
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "jdtray/JdTrayAgent",
                                                "safeSystemTray", "()Ljava/awt/SystemTray;", false);
                                        return;
                                    }
                                    if ("getTrayIconSize".equals(mname)
                                            && "()Ljava/awt/Dimension;".equals(mdesc)) {
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "jdtray/JdTrayAgent",
                                                "trayIconSize",
                                                "(Ljava/awt/SystemTray;)Ljava/awt/Dimension;", false);
                                        return;
                                    }
                                    if ("add".equals(mname) && "(Ljava/awt/TrayIcon;)V".equals(mdesc)) {
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "jdtray/JdTrayAgent",
                                                "skipAdd",
                                                "(Ljava/awt/SystemTray;Ljava/awt/TrayIcon;)V", false);
                                        return;
                                    }
                                    if ("remove".equals(mname) && "(Ljava/awt/TrayIcon;)Z".equals(mdesc)) {
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "jdtray/JdTrayAgent",
                                                "skipRemove",
                                                "(Ljava/awt/SystemTray;Ljava/awt/TrayIcon;)Z", false);
                                        return;
                                    }
                                    if ("getTrayIcons".equals(mname)
                                            && "()[Ljava/awt/TrayIcon;".equals(mdesc)) {
                                        super.visitMethodInsn(Opcodes.INVOKESTATIC, "jdtray/JdTrayAgent",
                                                "fakeTrayIcons",
                                                "(Ljava/awt/SystemTray;)[Ljava/awt/TrayIcon;", false);
                                        return;
                                    }
                                }
                                super.visitMethodInsn(opcode, owner, mname, mdesc, isInterface);
                            }
                        };
                    }
                };
                reader.accept(visitor, 0);
                byte[] result = writer.toByteArray();
                if ("org/jdownloader/gui/jdtrayicon/TrayExtension".equals(className)) {
                    transformedTrayClass = true;
                } else if ("jd/gui/swing/jdgui/JDGui".equals(className)) {
                    transformedJdGuiClass = true;
                }
                return result;
            } catch (Throwable t) {
                t.printStackTrace();
                return null;
            }
        }
    }
}
