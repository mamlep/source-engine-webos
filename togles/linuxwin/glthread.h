// webOS: GL command thread (see glthread.cpp)
#ifndef GLTHREAD_H
#define GLTHREAD_H

#ifdef PLATFORM_WEBOS
bool GLT_Start( void ( *pfnInit )( void * ), void *pArg );
bool GLT_Active();
bool GLT_OnGLThread();
// Runs fn( copy of pData ) on the GL thread, in order with the recorded GL calls. For small blocks.
void GLT_PushCallback( void ( *fn )( void * ), const void *pData, int nBytes );
// Runs fn( pArg ) on the GL thread and waits for it.
void GLT_RunSync( void ( *fn )( void * ), void *pArg, const char *pName );
void GLT_Finish();
void GLT_Stop();
void GLT_SetRelease( void ( *pfnRelease )( void * ), void *pArg );
void GLT_FrameStats( int nFrames );
void GLT_FrameEnd();
#endif

#endif
