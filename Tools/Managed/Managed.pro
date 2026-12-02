TEMPLATE = app
TARGET = wasmjit-managed
CONFIG += console c++2a
CONFIG -= qt

include(../../WasmBase/WasmBase.pri)
INCLUDEPATH += $$PWD

SOURCES += main.cpp

LIBS += -L$$OUT_PWD/../../WasmBase -lWasmBase
QMAKE_LFLAGS += -Wl,-rpath,\'\$$ORIGIN/../../WasmBase\'
QMAKE_LFLAGS += -Wl,-rpath,\'\$$ORIGIN/../../extern/MhLib/Elvavena\'
QMAKE_LFLAGS += -Wl,-rpath,\'\$$ORIGIN/../../extern/MhLib/Euphemy\'
