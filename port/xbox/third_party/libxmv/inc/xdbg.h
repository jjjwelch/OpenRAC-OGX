/* The port's stand-in for RXDK's internal xdbg.h: the decoder's checks and debug breaks, which are
 * empty in a release build (DBG unset), as they are in RXDK's libxmv.lib. */
#ifndef _XDBG_H
#define _XDBG_H
#ifndef ASSERT
#define ASSERT(exp)
#endif
#ifndef ASSERTMSG
#define ASSERTMSG(msg, exp)
#endif
#ifndef RIP
#define RIP(msg) {}
#endif
#define XDebugError(module, msg) ((void)0)
#endif
