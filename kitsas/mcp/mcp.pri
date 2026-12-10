# Kitsas MCP -palvelin (oma build)
# Sisällytetään kitsas.pro:sta: include(mcp/mcp.pri)

QT += network

HEADERS += \
    $$PWD/mcptyokalu.h \
    $$PWD/mcpkutsu.h \
    $$PWD/mcpasetukset.h \
    $$PWD/mcpapu.h \
    $$PWD/mcppalvelin.h \
    $$PWD/mcpmaaritys.h \
    $$PWD/budjettimuutos.h \
    $$PWD/mcpvahvistusdialogi.h

SOURCES += \
    $$PWD/mcpkutsu.cpp \
    $$PWD/mcpasetukset.cpp \
    $$PWD/mcpapu.cpp \
    $$PWD/mcppalvelin.cpp \
    $$PWD/mcpmaaritys.cpp \
    $$PWD/budjettimuutos.cpp \
    $$PWD/mcpvahvistusdialogi.cpp \
    $$PWD/tyokalut/kirjanpitotyokalut.cpp \
    $$PWD/tyokalut/saldotyokalut.cpp \
    $$PWD/tyokalut/tositetyokalut.cpp \
    $$PWD/tyokalut/budjettityokalut.cpp
