#
# Copyright (C) Dolphin Interconnect Solutions AS, 2025-2026. ALL RIGHTS RESERVED.
# See file LICENSE for terms.
#

if HAVE_SISCI

module_LTLIBRARIES    = libuct_sisci.la

libuct_sisci_la_CPPFLAGS = $(BASE_CPPFLAGS) $(SISCI_CPPFLAGS)
libuct_sisci_la_CFLAGS   = $(BASE_CFLAGS) -D_REENTRANT
libuct_sisci_la_LIBADD   = $(top_builddir)/src/ucs/libucs.la \
                        $(top_builddir)/src/uct/libuct.la \
                        $(SISCI_LIBS)
libuct_sisci_la_LDFLAGS  = $(SISCI_LDFLAGS) -version-info $(SOVERSION)

noinst_HEADERS = \
	sisci_iface.h \
	sisci_md.h \
	sisci_ep.h \
	sisci_api_helper.h

libuct_sisci_la_SOURCES =  \
	sisci_iface.c \
	sisci_md.c \
	sisci_ep.c \
	sisci_api_helper.c

include $(top_srcdir)/config/module.am

endif
