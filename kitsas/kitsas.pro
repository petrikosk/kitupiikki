# Kitsas (c) Arto Hyvättinen ja Kitsas Oy
# GPL License
#
# Tässä tiedostossa on tarvittavien kirjastojen
# määrittelyt. Muokkaa tarvittaessa tiedoston paikallista
# kopiota

# CONFIG(release, debug|release):DEFINES += QT_NO_DEBUG_OUTPUT



linux {
    DEFINES += USE_ZIPLIB
    LIBS += -lzip
}

windows {
 #   DEFINES += USE_ZIPLIB
 #   LIBS += -lzip
    # OpenJPEG: ympäristömuuttuja OPENJPEG_DIR, muuten ../../deps, muuten upstreamin oletuspolku
    OPENJPEG_DIR = $$(OPENJPEG_DIR)
    isEmpty(OPENJPEG_DIR):exists($$PWD/../../deps/openjpeg-v2.5.0-windows-x64/openjpeg-v2.5.0-windows-x64/lib) {
        OPENJPEG_DIR = $$PWD/../../deps/openjpeg-v2.5.0-windows-x64/openjpeg-v2.5.0-windows-x64
    }
    isEmpty(OPENJPEG_DIR): OPENJPEG_DIR = $$PWD/../../../../openjpeg-v2.5.0-windows-x64/openjpeg-v2.5.0-windows-x64
    LIBS += -L$$OPENJPEG_DIR/lib/ -lopenjp2
    INCLUDEPATH += $$OPENJPEG_DIR/include
    DEPENDPATH += $$OPENJPEG_DIR/include
    LIBS += -lbcrypt


}

macx {
}


# Otetaan mukaan tiedostot, joissa määritellään
# Kitsaan käyttämät Qt-määrittelyt sekä
# lähdekoodit.

include(kitsas.pri)
include(sources.pri) 
include(pdftuonti.pri)
include(mcp/mcp.pri)



