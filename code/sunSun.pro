QT += widgets network

CONFIG += c++17

TARGET = sunSun
TEMPLATE = app

#---------- VisionMaster 4.4.0 算子 SDK（MVDAlgorithmSDK，纯 SDK、不使用 .sol 方案文件） ----------
VM_ROOT = $$(VM_ROOT)
isEmpty(VM_ROOT) {
    VM_ROOT = D:/visionmaster/VisionMaster4.4.0
}
ALGO_SDK = $$VM_ROOT/MVDAlgorithmSDK
INCLUDEPATH += $$ALGO_SDK/Includes/Common/VisionDesigner \
               $$ALGO_SDK/Includes/Algorithms
LIBS += -L$$ALGO_SDK/Libraries/x64/Algorithms \
        -L$$ALGO_SDK/Libraries/x64/Common \
        -lMVDCNNDetectCpp -lMVDImageFilterCpp -lMVDImageBinaryCpp -lMVDRectangleFindCpp \
        -lMVDImageEnhanceCpp \
        -lMVDImageCpp -lMVDShapeCpp
win32: LIBS += -lole32

SOURCES += \
    main.cpp \
    mainwindow.cpp \
    maininterface.cpp \
    imagebrowser.cpp \
    historypage.cpp \
    systemconfigdialog.cpp \
    dialogs.cpp \
    dialogframe.cpp \
    widgets.cpp \
    mvdalgoengine.cpp \
    detectioncontroller.cpp \
    commchannel.cpp \
    stitcher.cpp \
    userstore.cpp \
    historystore.cpp

HEADERS += \
    theme.h \
    appconfig.h \
    appsettings.h \
    widgets.h \
    imagebrowser.h \
    mainwindow.h \
    maininterface.h \
    historypage.h \
    systemconfigdialog.h \
    dialogs.h \
    dialogframe.h \
    vmtypes.h \
    mvdalgoengine.h \
    detectioncontroller.h \
    commchannel.h \
    stitcher.h \
    userstore.h \
    historystore.h \
    defectnames.h \
    defectpostprocess.h

RESOURCES += uiassets.qrc

# exe 文件图标（资源管理器/任务栏/快捷方式）；运行期窗口图标见 main.cpp 的 setWindowIcon。
# rc.exe 按 ANSI 解析路径，本项目所在的“…\分步骤实现\”含中文，直接给绝对路径会报
# RC2135 file not found；因此先复制到纯 ASCII 的临时目录再把该路径交给 RC_ICONS。
win32 {
    ICON_ASCII = $$clean_path($$getenv(TEMP))/sunSun_app.ico
    system("cmd /c copy /Y \"$$shell_path($$PWD/app.ico)\" \"$$shell_path($$ICON_ASCII)\" >NUL 2>&1")
    RC_ICONS = $$ICON_ASCII
}

# 中文源码 UTF-8
msvc: QMAKE_CXXFLAGS += /utf-8

# Default rules for deployment.
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
