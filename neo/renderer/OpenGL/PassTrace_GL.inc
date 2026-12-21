/*
==============================================================================================

r_passTrace N: the render passes a tile based GPU runs for a frame's GL calls, on the phone and with any driver

While it is on, the backend's GL entry points (glad's pointers, under the multi draw queue's flush wrappers when those
are in: MultiDrawFlush_GL.inc, so a queued draw counts where it is drawn) are the tracer's, which counts what each
pass loads into the tiles and stores from them: a pass begins with the first draw or clear after a frame buffer is
bound; an attachment its frame buffer does not clear (whole, before any draw) and that was not invalidated since its
last pass is loaded; the pass ends at the next bind of another frame buffer, a blit, a copy, a read back, a flush or
the swap. That is what a tiler's driver has to do for those calls (the counting of the desktop stand's tracer); a
driver may do worse, never better. Under ANGLE the report also has ANGLE's own counters of the frame
(GL_AMD_performance_monitor: its render passes, attachment loads and stores, unresolves of its emulated
multisampled render-to-texture).

Every N frames one line in the log: the passes and loads of a frame (lowest..highest over the N frames), then the
passes of the frame with the most loads when there were any, or when the frame's passes changed since the last
report. 0: glad's pointers are the backend's own again, nothing is counted. GL calls of another thread pass through.

r_passTraceAngle 1 (ANGLE): its counters are read around every traced call (and uploads, buffer maps, draw/read buffer
choices, which the pass counting leaves alone), and the listing of a frame, given at every report, says where ANGLE
began a render pass or loaded an attachment ("in" the call, or "before" it: in a call not traced since the last one).
ANGLE counts a render pass where it begins it, its loads where it ends it. Slow.

Included by RenderBackend_GL.cpp after MultiDrawFlush_GL.inc (Android, OpenGL ES).

==============================================================================================
*/

#include <unordered_map>

static idCVar r_passTrace( "r_passTrace", "0", CVAR_RENDERER | CVAR_INTEGER,
	"every N frames one line in the log: the render passes a tiler runs for a frame and what each loads and stores "
	"(counted from the GL calls, any driver; under ANGLE also its own counters of the frame); 0 off", 0, 100000 );
static idCVar r_passTraceAngle( "r_passTraceAngle", "0", CVAR_RENDERER | CVAR_BOOL,
	"with r_passTrace under ANGLE: its counters read around every traced GL call, the listing of every report says where "
	"ANGLE began its render passes and loaded attachments (slow)" );

namespace
{
	enum { PT_C0, PT_C1, PT_C2, PT_DS, PT_NUM_ATT };
	const char* const ptAttName[PT_NUM_ATT] = { "c0", "c1", "c2", "ds" };

	struct ptAttachment_t
	{
		bool	present = false;
		bool	invalid = false;	// invalidated (or never drawn) since its last pass: the next one need not load it
		int		bytes = 4;			// a pixel of it in memory (its format; a multisampled renderbuffer's samples too)
	};
	struct ptFrameBuffer_t
	{
		ptAttachment_t att[PT_NUM_ATT];
	};

	struct ptPass_t
	{
		bool	live = false;
		GLuint	fb = 0;
		int		w = 0, h = 0, draws = 0;
		bool	touched = false;
		bool	load[PT_NUM_ATT] = {}, store[PT_NUM_ATT] = {};
	};

	struct ptWindow_t
	{
		int			frames = 0;
		int			minPasses = 0, maxPasses = 0, minLoads = 0, maxLoads = 0, maxColorLoads = 0, maxDepthLoads = 0;
		double		loadMB = 0, storeMB = 0, copyMB = 0;
		std::string	worstText;	// the passes of the frame with the most loads
		int			worstLoads = -1;
		std::string	lastText;
		std::string	mostText;	// the passes of the first frame with the most passes
		int			mostPasses = -1;
	};

	bool									ptInstalled;
	pthread_t								ptThread;
	std::unordered_map<GLuint, ptFrameBuffer_t>	ptFrameBuffers;
	GLuint									ptDrawFB, ptReadFB;
	int										ptViewportW, ptViewportH;
	bool									ptScissorOn;
	int										ptScissorX, ptScissorY, ptScissorW = 1 << 30, ptScissorH = 1 << 30;
	bool									ptDepthMask = true, ptColorMask = true;
	ptPass_t								ptPass;
	std::string								ptFrameText;
	int										ptFramePasses, ptFrameLoads, ptFrameColorLoads, ptFrameDepthLoads;
	double									ptFrameLoadMB, ptFrameStoreMB, ptFrameCopyMB;
	ptWindow_t								ptWin;
	int										ptLastReportedPasses = -1;
	bool									ptAngleCalls;	// r_passTraceAngle in effect (ANGLE's counters found)

	inline bool PT_Ours()
	{
		return pthread_equal( pthread_self(), ptThread ) != 0;
	}

	// the bytes a pixel of what is attached at k of the frame buffer bound to target: its components' bits rounded up to
	// a power of two, times the samples of a renderbuffer stored with them (glRenderbufferStorageMultisample: only
	// where EXT_multisampled_render_to_texture is missing, which keeps the samples on the tile); 0 nothing attached
	int PT_AttachmentBytes( GLenum target, int k )
	{
		if( glad_glGetFramebufferAttachmentParameteriv == NULL )
		{
			return 4;
		}
		GLenum point = k == PT_DS ? GL_DEPTH_ATTACHMENT : GLenum( GL_COLOR_ATTACHMENT0 + k );
		GLint type = GL_NONE;
		glad_glGetFramebufferAttachmentParameteriv( target, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type );
		GLint stencilType = GL_NONE;
		if( k == PT_DS )
		{
			glad_glGetFramebufferAttachmentParameteriv( target, GL_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &stencilType );
			if( type == GL_NONE )
			{
				type = stencilType;
				point = GL_STENCIL_ATTACHMENT;
			}
		}
		if( type == GL_NONE )
		{
			return 0;
		}
		GLint bits = 0, v = 0;
		if( k == PT_DS )
		{
			if( point == GL_DEPTH_ATTACHMENT )
			{
				glad_glGetFramebufferAttachmentParameteriv( target, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE, &v );
				bits += v;
			}
			if( stencilType != GL_NONE )
			{
				v = 0;
				glad_glGetFramebufferAttachmentParameteriv( target, GL_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE, &v );
				bits += v;
			}
		}
		else
		{
			static const GLenum sizes[] = { GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE,
											GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE, GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE };
			for( GLenum q : sizes )
			{
				v = 0;
				glad_glGetFramebufferAttachmentParameteriv( target, point, q, &v );
				bits += v;
			}
		}
		int bytes = 1;
		while( bytes * 8 < bits )
		{
			bytes *= 2;
		}
		if( type == GL_RENDERBUFFER && !glConfig.hasMSAAEXT && glad_glGetRenderbufferParameteriv != NULL )
		{
			GLint name = 0, bound = 0, samples = 0;
			glad_glGetFramebufferAttachmentParameteriv( target, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name );
			glad_glGetIntegerv( GL_RENDERBUFFER_BINDING, &bound );
			glad_glBindRenderbuffer( GL_RENDERBUFFER, GLuint( name ) );
			glad_glGetRenderbufferParameteriv( GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &samples );
			glad_glBindRenderbuffer( GL_RENDERBUFFER, GLuint( bound ) );
			bytes *= Max( 1, int( samples ) );
		}
		return bytes;
	}

	// a texture's bytes a texel: the render target pool's description, else 4
	int PT_TextureBytes( GLuint texture )
	{
		const RenderTarget* rt = Framebuffer::renderTargetPool.FindTexture( texture );
		const int bytes = rt != NULL ? R_InternalFormatBytes( rt->desc.internalFormat ) : 0;
		return bytes > 0 ? bytes : 4;
	}

	ptFrameBuffer_t& PT_Lookup( GLuint fb )
	{
		auto it = ptFrameBuffers.find( fb );
		if( it != ptFrameBuffers.end() )
		{
			return it->second;
		}
		ptFrameBuffer_t& entry = ptFrameBuffers[fb];
		if( fb == 0 )
		{
			// the window: color and depth/stencil, nothing of it kept from the frame before
			entry.att[PT_C0].present = entry.att[PT_DS].present = true;
			entry.att[PT_C0].invalid = entry.att[PT_DS].invalid = true;
		}
		else if( fb == ptDrawFB && glad_glGetFramebufferAttachmentParameteriv != NULL )
		{
			// made before the tracer started: what is attached, asked once (it is bound now)
			static const GLenum points[PT_NUM_ATT] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT0 + 1, GL_COLOR_ATTACHMENT0 + 2, GL_DEPTH_ATTACHMENT };
			for( int i = 0; i < PT_NUM_ATT; i++ )
			{
				GLint type = GL_NONE;
				glad_glGetFramebufferAttachmentParameteriv( GL_DRAW_FRAMEBUFFER, points[i], GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type );
				if( i == PT_DS && type == GL_NONE )
				{
					glad_glGetFramebufferAttachmentParameteriv( GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type );
				}
				entry.att[i].present = type != GL_NONE;
				if( entry.att[i].present )
				{
					entry.att[i].bytes = Max( 1, PT_AttachmentBytes( GL_DRAW_FRAMEBUFFER, i ) );
				}
			}
		}
		return entry;
	}

	void PT_EndPass( const char* why )
	{
		if( !ptPass.live )
		{
			return;
		}
		ptPass.live = false;
		if( !ptPass.draws && !ptPass.touched )
		{
			return;
		}
		ptFrameBuffer_t& fb = PT_Lookup( ptPass.fb );
		const double pixels = double( ptPass.w ) * ptPass.h / 1e6;
		char line[256];
		int n = idStr::snPrintf( line, sizeof( line ), "  fbo %u %dx%d draws %d", ptPass.fb, ptPass.w, ptPass.h, ptPass.draws );
		for( int i = 0; i < PT_NUM_ATT; i++ )
		{
			if( !fb.att[i].present )
			{
				continue;
			}
			if( ptPass.load[i] )
			{
				n += idStr::snPrintf( line + n, sizeof( line ) - n, " LOAD-%s/%d", ptAttName[i], fb.att[i].bytes );
				ptFrameLoads++;
				( i == PT_DS ? ptFrameDepthLoads : ptFrameColorLoads )++;
				ptFrameLoadMB += pixels * fb.att[i].bytes;
			}
			if( ptPass.store[i] )
			{
				n += idStr::snPrintf( line + n, sizeof( line ) - n, " store-%s/%d", ptAttName[i], fb.att[i].bytes );
				ptFrameStoreMB += pixels * fb.att[i].bytes;
			}
		}
		idStr::snPrintf( line + n, sizeof( line ) - n, " (%s)\n", why );
		ptFrameText += line;
		ptFramePasses++;
	}

	void PT_BeginPass()
	{
		if( ptPass.live )
		{
			return;
		}
		ptPass = ptPass_t();
		ptPass.live = true;
		ptPass.fb = ptDrawFB;
		if( ptAngleCalls )
		{
			ptFrameText += va( "  [a pass of fbo %u begins]\n", ptDrawFB );
		}
		ptPass.w = ptViewportW;
		ptPass.h = ptViewportH;
		ptFrameBuffer_t& fb = PT_Lookup( ptDrawFB );
		for( int i = 0; i < PT_NUM_ATT; i++ )
		{
			ptPass.load[i] = fb.att[i].present && !fb.att[i].invalid;
			ptPass.store[i] = fb.att[i].present;
			fb.att[i].invalid = false;
		}
	}

	void PT_Draw()
	{
		if( !PT_Ours() )
		{
			return;
		}
		PT_BeginPass();
		if( !ptPass.draws && !ptPass.touched )
		{
			ptPass.w = ptViewportW;
			ptPass.h = ptViewportH;
		}
		else
		{
			ptPass.w = Max( ptPass.w, ptViewportW );
			ptPass.h = Max( ptPass.h, ptViewportH );
		}
		ptPass.draws++;
	}

	void PT_End( const char* why )
	{
		if( PT_Ours() )
		{
			PT_EndPass( why );
		}
	}

	bool PT_FullScissor()
	{
		return !ptScissorOn || ( ptScissorX <= 0 && ptScissorY <= 0 && ptScissorX + ptScissorW >= ptViewportW && ptScissorY + ptScissorH >= ptViewportH );
	}

	void PT_Invalidate( GLenum target, GLsizei count, const GLenum* attachments )
	{
		if( !PT_Ours() )
		{
			return;
		}
		const GLuint id = target == GL_READ_FRAMEBUFFER ? ptReadFB : ptDrawFB;
		ptFrameBuffer_t& fb = PT_Lookup( id );
		const bool drawn = ptPass.live && ptPass.fb == id && ( ptPass.draws || ptPass.touched );
		for( GLsizei i = 0; i < count; i++ )
		{
			const GLenum a = attachments[i];
			int k = -1;
			if( a == GL_DEPTH_ATTACHMENT || a == GL_STENCIL_ATTACHMENT || a == GL_DEPTH_STENCIL_ATTACHMENT || a == GL_DEPTH || a == GL_STENCIL )
			{
				k = PT_DS;
			}
			else if( a == GL_COLOR )
			{
				k = PT_C0;	// the window's color
			}
			else if( a >= GL_COLOR_ATTACHMENT0 && a <= GL_COLOR_ATTACHMENT0 + 2 )
			{
				k = int( a - GL_COLOR_ATTACHMENT0 );
			}
			if( k < 0 )
			{
				continue;
			}
			fb.att[k].invalid = true;
			if( drawn )
			{
				ptPass.store[k] = false;
			}
			else if( ptPass.live && ptPass.fb == id )
			{
				ptPass.load[k] = false;
			}
		}
	}

	// after the attach call: the bytes of what is attached now
	void PT_AttachBytes( GLenum target, GLenum attachment )
	{
		if( !PT_Ours() )
		{
			return;
		}
		const GLuint id = target == GL_READ_FRAMEBUFFER ? ptReadFB : ptDrawFB;
		const bool depth = attachment == GL_DEPTH_ATTACHMENT || attachment == GL_STENCIL_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT;
		const int k = depth ? int( PT_DS ) : int( attachment - GL_COLOR_ATTACHMENT0 );
		if( k < 0 || k >= PT_NUM_ATT || ( !depth && k >= PT_DS ) )
		{
			return;
		}
		const int bytes = PT_AttachmentBytes( target, k );
		ptFrameBuffer_t& fb = PT_Lookup( id );
		fb.att[k].present = bytes > 0;
		if( bytes > 0 )
		{
			fb.att[k].bytes = bytes;
		}
	}

	void PT_Attach( GLenum target, GLenum attachment )
	{
		if( !PT_Ours() )
		{
			return;
		}
		const GLuint id = target == GL_READ_FRAMEBUFFER ? ptReadFB : ptDrawFB;
		if( ptPass.live && ptPass.fb == id )
		{
			PT_EndPass( "attach" );
		}
		ptFrameBuffer_t& fb = PT_Lookup( id );
		for( int k = 0; k < PT_NUM_ATT; k++ )
		{
			const bool depth = attachment == GL_DEPTH_ATTACHMENT || attachment == GL_STENCIL_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT;
			if( ( k == PT_DS && depth ) || ( k < PT_DS && attachment == GLenum( GL_COLOR_ATTACHMENT0 + k ) ) )
			{
				fb.att[k].present = true;
				fb.att[k].invalid = false;
			}
		}
	}

	//==========================================================================
	// ANGLE's counters of the frame (GL_AMD_performance_monitor)
	//==========================================================================

	struct ptAngleCounter_t
	{
		const char*	name;
		bool		perFrame;	// ANGLE resets it at every present, the others keep growing
		int			index;
		uint64_t	last;
		bool		haveLast;
		uint64_t	sum, max;
	};
	ptAngleCounter_t ptAngleCounters[] =
	{
		{ "renderPasses", true }, { "colorLoadOpLoads", false }, { "depthLoadOpLoads", false }, { "stencilLoadOpLoads", false },
		{ "colorAttachmentUnresolves", false }, { "depthAttachmentUnresolves", false }, { "stencilAttachmentUnresolves", false },
		{ "colorStoreOpStores", false }, { "depthStoreOpStores", false }
	};
	bool					ptAngle;
	std::vector<uint8_t>	ptPerfResults;
	// r_passTraceAngle: the counters around every traced call (ptAngleCounters' first four, in this order)
	enum { PT_ANGLE_PASSES, PT_ANGLE_COLOR_LOADS, PT_ANGLE_DEPTH_LOADS, PT_ANGLE_STENCIL_LOADS, PT_ANGLE_CALL_COUNTERS };
	GLuint					ptPerfResultSize;
	uint64_t				ptAngleCallLast[PT_ANGLE_CALL_COUNTERS];
	bool					ptAngleCallHave;
	long long				ptFrameAnglePasses;

	void PT_InitAngle()
	{
		ptAngle = false;
		const char* renderer = ( const char* )glad_glGetString( GL_RENDERER );
		if( renderer == NULL || strstr( renderer, "ANGLE" ) == NULL || !GLAD_GL_AMD_performance_monitor
				|| glad_glGetPerfMonitorCountersAMD == NULL || glad_glGetPerfMonitorCounterStringAMD == NULL
				|| glad_glBeginPerfMonitorAMD == NULL || glad_glGetPerfMonitorCounterDataAMD == NULL )
		{
			return;
		}
		// ANGLE: one group ("vulkan"), monitor 0 only; it keeps the counters up to date while a monitor is begun
		GLint num = 0, maxActive = 0;
		glad_glGetPerfMonitorCountersAMD( 0, &num, &maxActive, 0, NULL );
		if( num <= 0 || num > 1024 )
		{
			return;
		}
		std::vector<GLuint> ids( num );
		glad_glGetPerfMonitorCountersAMD( 0, &num, &maxActive, num, ids.data() );
		for( ptAngleCounter_t& c : ptAngleCounters )
		{
			c.index = -1;
			c.last = c.sum = c.max = 0;
			c.haveLast = false;
		}
		for( GLint i = 0; i < num; i++ )
		{
			char name[96] = {};
			GLsizei length = 0;
			glad_glGetPerfMonitorCounterStringAMD( 0, ids[i], sizeof( name ) - 1, &length, name );
			for( ptAngleCounter_t& c : ptAngleCounters )
			{
				if( !strcmp( c.name, name ) )
				{
					c.index = ( int )ids[i];
				}
			}
		}
		glad_glBeginPerfMonitorAMD( 0 );
		while( glad_glGetError() != GL_NO_ERROR ) {}
		ptAngle = true;
		ptPerfResultSize = 0;
		GLint written = 0;
		glad_glGetPerfMonitorCounterDataAMD( 0, GL_PERFMON_RESULT_SIZE_AMD, sizeof( ptPerfResultSize ), &ptPerfResultSize, &written );
		if( ptPerfResultSize > ( 1u << 20 ) )
		{
			ptPerfResultSize = 0;
		}
		ptAngleCallHave = false;
	}

	void PT_ReadAngle()
	{
		GLuint size = 0;
		GLint written = 0;
		glad_glGetPerfMonitorCounterDataAMD( 0, GL_PERFMON_RESULT_SIZE_AMD, sizeof( size ), &size, &written );
		if( size == 0 || size > ( 1u << 20 ) )
		{
			return;
		}
		ptPerfResults.resize( size );
		written = 0;
		glad_glGetPerfMonitorCounterDataAMD( 0, GL_PERFMON_RESULT_AMD, ( GLsizei )size, ( GLuint* )ptPerfResults.data(), &written );
		struct triplet_t
		{
			uint32_t group, counter;
			uint64_t value;
		};
		const triplet_t* t = ( const triplet_t* )ptPerfResults.data();
		const int count = written > 0 ? int( size_t( written ) / sizeof( triplet_t ) ) : 0;
		for( int i = 0; i < count; i++ )
		{
			for( ptAngleCounter_t& c : ptAngleCounters )
			{
				if( t[i].group != 0 || c.index != ( int )t[i].counter )
				{
					continue;
				}
				const uint64_t frame = c.perFrame ? t[i].value : ( c.haveLast ? t[i].value - c.last : 0 );
				c.last = t[i].value;
				const bool first = !c.haveLast && !c.perFrame;
				c.haveLast = true;
				if( first )
				{
					continue;
				}
				c.sum += frame;
				c.max = Max( c.max, frame );
			}
		}
	}

	bool PT_AngleNow( uint64_t now[PT_ANGLE_CALL_COUNTERS] )
	{
		if( ptPerfResultSize == 0 )
		{
			return false;
		}
		ptPerfResults.resize( ptPerfResultSize );
		GLint written = 0;
		glad_glGetPerfMonitorCounterDataAMD( 0, GL_PERFMON_RESULT_AMD, ( GLsizei )ptPerfResultSize, ( GLuint* )ptPerfResults.data(), &written );
		struct triplet_t
		{
			uint32_t group, counter;
			uint64_t value;
		};
		const triplet_t* t = ( const triplet_t* )ptPerfResults.data();
		const int count = written > 0 ? int( size_t( written ) / sizeof( triplet_t ) ) : 0;
		int found = 0;
		for( int i = 0; i < count; i++ )
		{
			for( int k = 0; k < PT_ANGLE_CALL_COUNTERS; k++ )
			{
				if( t[i].group == 0 && ptAngleCounters[k].index == ( int )t[i].counter )
				{
					now[k] = t[i].value;
					found++;
				}
			}
		}
		return found == PT_ANGLE_CALL_COUNTERS;
	}

	// what ANGLE did since the last reading: "before" a call (in calls not traced), or "in" it
	void PT_AngleCall( const char* name, bool in )
	{
		if( !ptAngleCalls || !PT_Ours() )
		{
			return;
		}
		uint64_t now[PT_ANGLE_CALL_COUNTERS];
		if( !PT_AngleNow( now ) )
		{
			return;
		}
		long long d[PT_ANGLE_CALL_COUNTERS];
		bool changed = false;
		for( int k = 0; k < PT_ANGLE_CALL_COUNTERS; k++ )
		{
			// (the render passes go back to 0 at the present, the loads keep growing)
			d[k] = !ptAngleCallHave ? 0 : now[k] >= ptAngleCallLast[k] ? ( long long )( now[k] - ptAngleCallLast[k] ) : ( long long )now[k];
			changed |= d[k] != 0;
			ptAngleCallLast[k] = now[k];
		}
		ptAngleCallHave = true;
		if( changed )
		{
			ptFrameAnglePasses += d[PT_ANGLE_PASSES];
			ptFrameText += va( "  ANGLE: %lld pass begun, loads c %lld d %lld s %lld, %s %s (fbo %u)\n", d[PT_ANGLE_PASSES], d[PT_ANGLE_COLOR_LOADS],
							   d[PT_ANGLE_DEPTH_LOADS], d[PT_ANGLE_STENCIL_LOADS], in ? "in" : "before", name, ptDrawFB );
		}
	}

	//==========================================================================
	// The hooks: each counts, then calls the function under it
	//==========================================================================

	static decltype( glad_glBindFramebuffer ) pt_real_glBindFramebuffer;
	static void APIENTRY pt_glBindFramebuffer( GLenum target, GLuint fb )
	{
		if( PT_Ours() )
		{
			if( target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER )
			{
				if( fb != ptDrawFB )
				{
					PT_EndPass( "bind" );
				}
				ptDrawFB = fb;
			}
			if( target != GL_DRAW_FRAMEBUFFER )
			{
				ptReadFB = fb;
			}
		}
		PT_AngleCall( "glBindFramebuffer", false );
		pt_real_glBindFramebuffer( target, fb );
		PT_AngleCall( "glBindFramebuffer", true );
		if( PT_Ours() && target != GL_READ_FRAMEBUFFER )
		{
			PT_Lookup( fb );
		}
	}
	static decltype( glad_glViewport ) pt_real_glViewport;
	static void APIENTRY pt_glViewport( GLint x, GLint y, GLsizei w, GLsizei h )
	{
		if( PT_Ours() )
		{
			ptViewportW = w;
			ptViewportH = h;
		}
		PT_AngleCall( "glViewport", false );
		pt_real_glViewport( x, y, w, h );
		PT_AngleCall( "glViewport", true );
	}
	static decltype( glad_glScissor ) pt_real_glScissor;
	static void APIENTRY pt_glScissor( GLint x, GLint y, GLsizei w, GLsizei h )
	{
		if( PT_Ours() )
		{
			ptScissorX = x;
			ptScissorY = y;
			ptScissorW = w;
			ptScissorH = h;
		}
		PT_AngleCall( "glScissor", false );
		pt_real_glScissor( x, y, w, h );
		PT_AngleCall( "glScissor", true );
	}
	static decltype( glad_glEnable ) pt_real_glEnable;
	static void APIENTRY pt_glEnable( GLenum cap )
	{
		if( cap == GL_SCISSOR_TEST && PT_Ours() )
		{
			ptScissorOn = true;
		}
		PT_AngleCall( "glEnable", false );
		pt_real_glEnable( cap );
		PT_AngleCall( "glEnable", true );
	}
	static decltype( glad_glDisable ) pt_real_glDisable;
	static void APIENTRY pt_glDisable( GLenum cap )
	{
		if( cap == GL_SCISSOR_TEST && PT_Ours() )
		{
			ptScissorOn = false;
		}
		PT_AngleCall( "glDisable", false );
		pt_real_glDisable( cap );
		PT_AngleCall( "glDisable", true );
	}
	static decltype( glad_glDepthMask ) pt_real_glDepthMask;
	static void APIENTRY pt_glDepthMask( GLboolean m )
	{
		if( PT_Ours() )
		{
			ptDepthMask = m != GL_FALSE;
		}
		PT_AngleCall( "glDepthMask", false );
		pt_real_glDepthMask( m );
		PT_AngleCall( "glDepthMask", true );
	}
	static decltype( glad_glColorMask ) pt_real_glColorMask;
	static void APIENTRY pt_glColorMask( GLboolean r, GLboolean g, GLboolean b, GLboolean a )
	{
		if( PT_Ours() )
		{
			ptColorMask = r && g && b && a;
		}
		PT_AngleCall( "glColorMask", false );
		pt_real_glColorMask( r, g, b, a );
		PT_AngleCall( "glColorMask", true );
	}
	static decltype( glad_glClear ) pt_real_glClear;
	static void APIENTRY pt_glClear( GLbitfield mask )
	{
		if( PT_Ours() )
		{
			PT_BeginPass();
			if( PT_FullScissor() && !ptPass.draws )
			{
				if( ( mask & GL_COLOR_BUFFER_BIT ) && ptColorMask )
				{
					ptPass.load[PT_C0] = ptPass.load[PT_C1] = ptPass.load[PT_C2] = false;
				}
				// depth and stencil: the whole attachment
				if( ( mask & ( GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT ) ) == ( GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT ) && ptDepthMask )
				{
					ptPass.load[PT_DS] = false;
				}
			}
			ptPass.touched = true;
		}
		PT_AngleCall( "glClear", false );
		pt_real_glClear( mask );
		PT_AngleCall( "glClear", true );
	}
	static decltype( glad_glInvalidateFramebuffer ) pt_real_glInvalidateFramebuffer;
	static void APIENTRY pt_glInvalidateFramebuffer( GLenum target, GLsizei n, const GLenum* a )
	{
		PT_Invalidate( target, n, a );
		PT_AngleCall( "glInvalidateFramebuffer", false );
		pt_real_glInvalidateFramebuffer( target, n, a );
		PT_AngleCall( "glInvalidateFramebuffer", true );
	}
	static decltype( glad_glDiscardFramebufferEXT ) pt_real_glDiscardFramebufferEXT;
	static void APIENTRY pt_glDiscardFramebufferEXT( GLenum target, GLsizei n, const GLenum* a )
	{
		PT_Invalidate( target, n, a );
		PT_AngleCall( "glDiscardFramebufferEXT", false );
		pt_real_glDiscardFramebufferEXT( target, n, a );
		PT_AngleCall( "glDiscardFramebufferEXT", true );
	}
	static decltype( glad_glFramebufferTexture2D ) pt_real_glFramebufferTexture2D;
	static void APIENTRY pt_glFramebufferTexture2D( GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l )
	{
		PT_Attach( t, a );
		PT_AngleCall( "glFramebufferTexture2D", false );
		pt_real_glFramebufferTexture2D( t, a, tt, tex, l );
		PT_AngleCall( "glFramebufferTexture2D", true );
		PT_AttachBytes( t, a );
	}
	static decltype( glad_glFramebufferTextureLayer ) pt_real_glFramebufferTextureLayer;
	static void APIENTRY pt_glFramebufferTextureLayer( GLenum t, GLenum a, GLuint tex, GLint l, GLint layer )
	{
		PT_Attach( t, a );
		PT_AngleCall( "glFramebufferTextureLayer", false );
		pt_real_glFramebufferTextureLayer( t, a, tex, l, layer );
		PT_AngleCall( "glFramebufferTextureLayer", true );
		PT_AttachBytes( t, a );
	}
	static decltype( glad_glFramebufferRenderbuffer ) pt_real_glFramebufferRenderbuffer;
	static void APIENTRY pt_glFramebufferRenderbuffer( GLenum t, GLenum a, GLenum rt, GLuint rb )
	{
		PT_Attach( t, a );
		PT_AngleCall( "glFramebufferRenderbuffer", false );
		pt_real_glFramebufferRenderbuffer( t, a, rt, rb );
		PT_AngleCall( "glFramebufferRenderbuffer", true );
		PT_AttachBytes( t, a );
	}
	static decltype( glad_glFramebufferTexture2DMultisampleEXT ) pt_real_glFramebufferTexture2DMultisampleEXT;
	static void APIENTRY pt_glFramebufferTexture2DMultisampleEXT( GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l, GLsizei s )
	{
		PT_Attach( t, a );
		PT_AngleCall( "glFramebufferTexture2DMultisampleEXT", false );
		pt_real_glFramebufferTexture2DMultisampleEXT( t, a, tt, tex, l, s );
		PT_AngleCall( "glFramebufferTexture2DMultisampleEXT", true );
		PT_AttachBytes( t, a );
	}
	static decltype( glad_glDeleteFramebuffers ) pt_real_glDeleteFramebuffers;
	static void APIENTRY pt_glDeleteFramebuffers( GLsizei n, const GLuint* fbs )
	{
		if( PT_Ours() )
		{
			for( GLsizei i = 0; i < n; i++ )
			{
				if( ptPass.live && ptPass.fb == fbs[i] )
				{
					PT_EndPass( "delete" );
				}
				if( fbs[i] != 0 )
				{
					ptFrameBuffers.erase( fbs[i] );
				}
			}
		}
		PT_AngleCall( "glDeleteFramebuffers", false );
		pt_real_glDeleteFramebuffers( n, fbs );
		PT_AngleCall( "glDeleteFramebuffers", true );
	}
	static decltype( glad_glBlitFramebuffer ) pt_real_glBlitFramebuffer;
	static void APIENTRY pt_glBlitFramebuffer( GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield m, GLenum q )
	{
		if( PT_Ours() )
		{
			PT_EndPass( "BLIT" );
			const double before = ptFrameCopyMB;
			// read and written in memory (a resolve into an open pass can stay on the tile under ANGLE: an upper bound)
			const double src = double( abs( c - a ) ) * abs( d - b ) / 1e6, dst = double( abs( g - e ) ) * abs( h - f ) / 1e6;
			ptFrameBuffer_t& rf = PT_Lookup( ptReadFB );
			ptFrameBuffer_t& df = PT_Lookup( ptDrawFB );
			if( m & GL_COLOR_BUFFER_BIT )
			{
				ptFrameCopyMB += src * rf.att[PT_C0].bytes + dst * df.att[PT_C0].bytes;
			}
			if( m & ( GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT ) )
			{
				ptFrameCopyMB += src * rf.att[PT_DS].bytes + dst * df.att[PT_DS].bytes;
			}
			char line[96];
			idStr::snPrintf( line, sizeof( line ), "  BLIT fbo %u -> %u (%.1f MB)\n", ptReadFB, ptDrawFB, ptFrameCopyMB - before );
			ptFrameText += line;
		}
		PT_AngleCall( "glBlitFramebuffer", false );
		pt_real_glBlitFramebuffer( a, b, c, d, e, f, g, h, m, q );
		PT_AngleCall( "glBlitFramebuffer", true );
	}
	static decltype( glad_glCopyTexSubImage2D ) pt_real_glCopyTexSubImage2D;
	static void APIENTRY pt_glCopyTexSubImage2D( GLenum t, GLint l, GLint x, GLint y, GLint a, GLint b, GLsizei w, GLsizei h )
	{
		PT_End( "COPYTEX" );
		if( PT_Ours() )
		{
			const double mb = 2.0 * w * h * PT_Lookup( ptReadFB ).att[PT_C0].bytes / 1e6;	// read and written
			ptFrameCopyMB += mb;
			ptFrameText += va( "  COPYTEX fbo %u %dx%d (%.1f MB)\n", ptReadFB, w, h, mb );
		}
		PT_AngleCall( "glCopyTexSubImage2D", false );
		pt_real_glCopyTexSubImage2D( t, l, x, y, a, b, w, h );
		PT_AngleCall( "glCopyTexSubImage2D", true );
	}
	static decltype( glad_glCopyTexImage2D ) pt_real_glCopyTexImage2D;
	static void APIENTRY pt_glCopyTexImage2D( GLenum t, GLint l, GLenum f, GLint x, GLint y, GLsizei w, GLsizei h, GLint b )
	{
		PT_End( "COPYTEX" );
		if( PT_Ours() )
		{
			const double mb = 2.0 * w * h * PT_Lookup( ptReadFB ).att[PT_C0].bytes / 1e6;	// read and written
			ptFrameCopyMB += mb;
			ptFrameText += va( "  COPYTEX fbo %u %dx%d (%.1f MB)\n", ptReadFB, w, h, mb );
		}
		PT_AngleCall( "glCopyTexImage2D", false );
		pt_real_glCopyTexImage2D( t, l, f, x, y, w, h, b );
		PT_AngleCall( "glCopyTexImage2D", true );
	}
	static decltype( glad_glCopyImageSubData ) pt_real_glCopyImageSubData;
	static void APIENTRY pt_glCopyImageSubData( GLuint a, GLenum b, GLint c, GLint d, GLint e, GLint f, GLuint g, GLenum h, GLint i, GLint j, GLint k, GLint l, GLsizei m, GLsizei n, GLsizei o )
	{
		PT_End( "COPYIMG" );
		if( PT_Ours() )
		{
			const double mb = 2.0 * m * n * Max( 1, int( o ) ) * PT_TextureBytes( a ) / 1e6;	// read and written
			ptFrameCopyMB += mb;
			ptFrameText += va( "  COPYIMG tex %u -> %u %dx%dx%d (%.1f MB)\n", a, g, m, n, Max( 1, int( o ) ), mb );
		}
		PT_AngleCall( "glCopyImageSubData", false );
		pt_real_glCopyImageSubData( a, b, c, d, e, f, g, h, i, j, k, l, m, n, o );
		PT_AngleCall( "glCopyImageSubData", true );
	}
	static decltype( glad_glFlush ) pt_real_glFlush;
	static void APIENTRY pt_glFlush()
	{
		PT_End( "FLUSH" );
		PT_AngleCall( "glFlush", false );
		pt_real_glFlush();
		PT_AngleCall( "glFlush", true );
	}
	static decltype( glad_glFinish ) pt_real_glFinish;
	static void APIENTRY pt_glFinish()
	{
		PT_End( "FINISH" );
		PT_AngleCall( "glFinish", false );
		pt_real_glFinish();
		PT_AngleCall( "glFinish", true );
	}
	static decltype( glad_glReadPixels ) pt_real_glReadPixels;
	static void APIENTRY pt_glReadPixels( GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, void* p )
	{
		PT_End( "READPIXELS" );
		PT_AngleCall( "glReadPixels", false );
		pt_real_glReadPixels( x, y, w, h, f, t, p );
		PT_AngleCall( "glReadPixels", true );
	}
	static decltype( glad_glDrawArrays ) pt_real_glDrawArrays;
	static void APIENTRY pt_glDrawArrays( GLenum m, GLint f, GLsizei n )
	{
		PT_Draw();
		PT_AngleCall( "glDrawArrays", false );
		pt_real_glDrawArrays( m, f, n );
		PT_AngleCall( "glDrawArrays", true );
	}
	static decltype( glad_glDrawElements ) pt_real_glDrawElements;
	static void APIENTRY pt_glDrawElements( GLenum m, GLsizei n, GLenum t, const void* i )
	{
		PT_Draw();
		PT_AngleCall( "glDrawElements", false );
		pt_real_glDrawElements( m, n, t, i );
		PT_AngleCall( "glDrawElements", true );
	}
	static decltype( glad_glDrawRangeElements ) pt_real_glDrawRangeElements;
	static void APIENTRY pt_glDrawRangeElements( GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void* i )
	{
		PT_Draw();
		PT_AngleCall( "glDrawRangeElements", false );
		pt_real_glDrawRangeElements( m, s, e, n, t, i );
		PT_AngleCall( "glDrawRangeElements", true );
	}
	static decltype( glad_glDrawArraysInstanced ) pt_real_glDrawArraysInstanced;
	static void APIENTRY pt_glDrawArraysInstanced( GLenum m, GLint f, GLsizei n, GLsizei c )
	{
		PT_Draw();
		PT_AngleCall( "glDrawArraysInstanced", false );
		pt_real_glDrawArraysInstanced( m, f, n, c );
		PT_AngleCall( "glDrawArraysInstanced", true );
	}
	static decltype( glad_glDrawElementsInstanced ) pt_real_glDrawElementsInstanced;
	static void APIENTRY pt_glDrawElementsInstanced( GLenum m, GLsizei n, GLenum t, const void* i, GLsizei c )
	{
		PT_Draw();
		PT_AngleCall( "glDrawElementsInstanced", false );
		pt_real_glDrawElementsInstanced( m, n, t, i, c );
		PT_AngleCall( "glDrawElementsInstanced", true );
	}
	static decltype( glad_glDrawElementsBaseVertex ) pt_real_glDrawElementsBaseVertex;
	static void APIENTRY pt_glDrawElementsBaseVertex( GLenum m, GLsizei n, GLenum t, const void* i, GLint b )
	{
		PT_Draw();
		PT_AngleCall( "glDrawElementsBaseVertex", false );
		pt_real_glDrawElementsBaseVertex( m, n, t, i, b );
		PT_AngleCall( "glDrawElementsBaseVertex", true );
	}
	static decltype( glad_glDrawRangeElementsBaseVertex ) pt_real_glDrawRangeElementsBaseVertex;
	static void APIENTRY pt_glDrawRangeElementsBaseVertex( GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void* i, GLint b )
	{
		PT_Draw();
		PT_AngleCall( "glDrawRangeElementsBaseVertex", false );
		pt_real_glDrawRangeElementsBaseVertex( m, s, e, n, t, i, b );
		PT_AngleCall( "glDrawRangeElementsBaseVertex", true );
	}
	static decltype( glad_glDrawElementsInstancedBaseVertex ) pt_real_glDrawElementsInstancedBaseVertex;
	static void APIENTRY pt_glDrawElementsInstancedBaseVertex( GLenum m, GLsizei n, GLenum t, const void* i, GLsizei c, GLint b )
	{
		PT_Draw();
		PT_AngleCall( "glDrawElementsInstancedBaseVertex", false );
		pt_real_glDrawElementsInstancedBaseVertex( m, n, t, i, c, b );
		PT_AngleCall( "glDrawElementsInstancedBaseVertex", true );
	}
	static decltype( glad_glDrawElementsInstancedBaseVertexBaseInstanceEXT ) pt_real_glDrawElementsInstancedBaseVertexBaseInstanceEXT;
	static void APIENTRY pt_glDrawElementsInstancedBaseVertexBaseInstanceEXT( GLenum m, GLsizei n, GLenum t, const void* i, GLsizei c, GLint b, GLuint bi )
	{
		PT_Draw();
		PT_AngleCall( "glDrawElementsInstancedBaseVertexBaseInstanceEXT", false );
		pt_real_glDrawElementsInstancedBaseVertexBaseInstanceEXT( m, n, t, i, c, b, bi );
		PT_AngleCall( "glDrawElementsInstancedBaseVertexBaseInstanceEXT", true );
	}
	static decltype( glad_glDrawArraysInstancedBaseInstanceEXT ) pt_real_glDrawArraysInstancedBaseInstanceEXT;
	static void APIENTRY pt_glDrawArraysInstancedBaseInstanceEXT( GLenum m, GLint f, GLsizei n, GLsizei c, GLuint bi )
	{
		PT_Draw();
		PT_AngleCall( "glDrawArraysInstancedBaseInstanceEXT", false );
		pt_real_glDrawArraysInstancedBaseInstanceEXT( m, f, n, c, bi );
		PT_AngleCall( "glDrawArraysInstancedBaseInstanceEXT", true );
	}
	static decltype( glad_glDrawElementsInstancedBaseInstanceEXT ) pt_real_glDrawElementsInstancedBaseInstanceEXT;
	static void APIENTRY pt_glDrawElementsInstancedBaseInstanceEXT( GLenum m, GLsizei n, GLenum t, const void* i, GLsizei c, GLuint bi )
	{
		PT_Draw();
		PT_AngleCall( "glDrawElementsInstancedBaseInstanceEXT", false );
		pt_real_glDrawElementsInstancedBaseInstanceEXT( m, n, t, i, c, bi );
		PT_AngleCall( "glDrawElementsInstancedBaseInstanceEXT", true );
	}
	static decltype( glad_glMultiDrawElementsIndirectEXT ) pt_real_glMultiDrawElementsIndirectEXT;
	static void APIENTRY pt_glMultiDrawElementsIndirectEXT( GLenum m, GLenum t, const void* i, GLsizei c, GLsizei s )
	{
		PT_Draw();
		PT_AngleCall( "glMultiDrawElementsIndirectEXT", false );
		pt_real_glMultiDrawElementsIndirectEXT( m, t, i, c, s );
		PT_AngleCall( "glMultiDrawElementsIndirectEXT", true );
	}
	static decltype( glad_glMultiDrawArraysIndirectEXT ) pt_real_glMultiDrawArraysIndirectEXT;
	static void APIENTRY pt_glMultiDrawArraysIndirectEXT( GLenum m, const void* i, GLsizei c, GLsizei s )
	{
		PT_Draw();
		PT_AngleCall( "glMultiDrawArraysIndirectEXT", false );
		pt_real_glMultiDrawArraysIndirectEXT( m, i, c, s );
		PT_AngleCall( "glMultiDrawArraysIndirectEXT", true );
	}

	// only ANGLE's counters around them (r_passTraceAngle): uploads, buffer maps, draw and read buffer choices
	static decltype( glad_glTexSubImage2D ) pt_real_glTexSubImage2D;
	static void APIENTRY pt_glTexSubImage2D( GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p )
	{
		PT_AngleCall( "glTexSubImage2D", false );
		pt_real_glTexSubImage2D( t, l, x, y, w, h, f, ty, p );
		PT_AngleCall( "glTexSubImage2D", true );
	}
	static decltype( glad_glTexSubImage3D ) pt_real_glTexSubImage3D;
	static void APIENTRY pt_glTexSubImage3D( GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p )
	{
		PT_AngleCall( "glTexSubImage3D", false );
		pt_real_glTexSubImage3D( t, l, x, y, z, w, h, d, f, ty, p );
		PT_AngleCall( "glTexSubImage3D", true );
	}
	static decltype( glad_glTexImage2D ) pt_real_glTexImage2D;
	static void APIENTRY pt_glTexImage2D( GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* p )
	{
		PT_AngleCall( "glTexImage2D", false );
		pt_real_glTexImage2D( t, l, i, w, h, b, f, ty, p );
		PT_AngleCall( "glTexImage2D", true );
	}
	static decltype( glad_glBufferData ) pt_real_glBufferData;
	static void APIENTRY pt_glBufferData( GLenum t, GLsizeiptr n, const void* p, GLenum u )
	{
		PT_AngleCall( "glBufferData", false );
		pt_real_glBufferData( t, n, p, u );
		PT_AngleCall( "glBufferData", true );
	}
	static decltype( glad_glBufferSubData ) pt_real_glBufferSubData;
	static void APIENTRY pt_glBufferSubData( GLenum t, GLintptr o, GLsizeiptr n, const void* p )
	{
		PT_AngleCall( "glBufferSubData", false );
		pt_real_glBufferSubData( t, o, n, p );
		PT_AngleCall( "glBufferSubData", true );
	}
	static decltype( glad_glMapBufferRange ) pt_real_glMapBufferRange;
	static void* APIENTRY pt_glMapBufferRange( GLenum t, GLintptr o, GLsizeiptr n, GLbitfield a )
	{
		PT_AngleCall( "glMapBufferRange", false );
		void* r = pt_real_glMapBufferRange( t, o, n, a );
		PT_AngleCall( "glMapBufferRange", true );
		return r;
	}
	static decltype( glad_glUnmapBuffer ) pt_real_glUnmapBuffer;
	static GLboolean APIENTRY pt_glUnmapBuffer( GLenum t )
	{
		PT_AngleCall( "glUnmapBuffer", false );
		const GLboolean r = pt_real_glUnmapBuffer( t );
		PT_AngleCall( "glUnmapBuffer", true );
		return r;
	}
	static decltype( glad_glFlushMappedBufferRange ) pt_real_glFlushMappedBufferRange;
	static void APIENTRY pt_glFlushMappedBufferRange( GLenum t, GLintptr o, GLsizeiptr n )
	{
		PT_AngleCall( "glFlushMappedBufferRange", false );
		pt_real_glFlushMappedBufferRange( t, o, n );
		PT_AngleCall( "glFlushMappedBufferRange", true );
	}
	static decltype( glad_glCopyBufferSubData ) pt_real_glCopyBufferSubData;
	static void APIENTRY pt_glCopyBufferSubData( GLenum r, GLenum w, GLintptr ro, GLintptr wo, GLsizeiptr n )
	{
		PT_AngleCall( "glCopyBufferSubData", false );
		pt_real_glCopyBufferSubData( r, w, ro, wo, n );
		PT_AngleCall( "glCopyBufferSubData", true );
	}
	static decltype( glad_glDrawBuffers ) pt_real_glDrawBuffers;
	static void APIENTRY pt_glDrawBuffers( GLsizei n, const GLenum* b )
	{
		PT_AngleCall( "glDrawBuffers", false );
		pt_real_glDrawBuffers( n, b );
		PT_AngleCall( "glDrawBuffers", true );
	}
	static decltype( glad_glReadBuffer ) pt_real_glReadBuffer;
	static void APIENTRY pt_glReadBuffer( GLenum b )
	{
		PT_AngleCall( "glReadBuffer", false );
		pt_real_glReadBuffer( b );
		PT_AngleCall( "glReadBuffer", true );
	}
	static decltype( glad_glGenerateMipmap ) pt_real_glGenerateMipmap;
	static void APIENTRY pt_glGenerateMipmap( GLenum t )
	{
		PT_AngleCall( "glGenerateMipmap", false );
		pt_real_glGenerateMipmap( t );
		PT_AngleCall( "glGenerateMipmap", true );
	}

	struct ptHook_t
	{
		void**	slot;	// glad's pointer, or the one under the multi draw queue's wrapper
		void**	real;
		void*	hook;
	};
	std::vector<ptHook_t> ptHooks;

	void PT_HookAll()
	{
		ptHooks.clear();
		// under the multi draw queue's flush wrapper when it is in front of glad's pointer (R_MDI_InstallFlushWrappers)
#define PT_INSTALL( name ) \
		{ \
			void** slot = ( glad_##name == mdi_##name ) ? ( void** )&mdi_real_##name : ( void** )&glad_##name; \
			if( *slot != NULL ) \
			{ \
				pt_real_##name = ( decltype( pt_real_##name ) )*slot; \
				*slot = ( void* )pt_##name; \
				ptHooks.push_back( { slot, ( void** )&pt_real_##name, ( void* )pt_##name } ); \
			} \
		}
		PT_INSTALL( glBindFramebuffer )
		PT_INSTALL( glViewport )
		PT_INSTALL( glScissor )
		PT_INSTALL( glEnable )
		PT_INSTALL( glDisable )
		PT_INSTALL( glDepthMask )
		PT_INSTALL( glColorMask )
		PT_INSTALL( glClear )
		PT_INSTALL( glInvalidateFramebuffer )
		PT_INSTALL( glDiscardFramebufferEXT )
		PT_INSTALL( glFramebufferTexture2D )
		PT_INSTALL( glFramebufferTextureLayer )
		PT_INSTALL( glFramebufferRenderbuffer )
		PT_INSTALL( glFramebufferTexture2DMultisampleEXT )
		PT_INSTALL( glDeleteFramebuffers )
		PT_INSTALL( glBlitFramebuffer )
		PT_INSTALL( glCopyTexSubImage2D )
		PT_INSTALL( glCopyTexImage2D )
		PT_INSTALL( glCopyImageSubData )
		PT_INSTALL( glFlush )
		PT_INSTALL( glFinish )
		PT_INSTALL( glReadPixels )
		PT_INSTALL( glDrawArrays )
		PT_INSTALL( glDrawElements )
		PT_INSTALL( glDrawRangeElements )
		PT_INSTALL( glDrawArraysInstanced )
		PT_INSTALL( glDrawElementsInstanced )
		PT_INSTALL( glDrawElementsBaseVertex )
		PT_INSTALL( glDrawRangeElementsBaseVertex )
		PT_INSTALL( glDrawElementsInstancedBaseVertex )
		PT_INSTALL( glDrawElementsInstancedBaseVertexBaseInstanceEXT )
		PT_INSTALL( glDrawArraysInstancedBaseInstanceEXT )
		PT_INSTALL( glDrawElementsInstancedBaseInstanceEXT )
		PT_INSTALL( glMultiDrawElementsIndirectEXT )
		PT_INSTALL( glMultiDrawArraysIndirectEXT )
		if( ptAngleCalls )
		{
			PT_INSTALL( glTexSubImage2D )
			PT_INSTALL( glTexSubImage3D )
			PT_INSTALL( glTexImage2D )
			PT_INSTALL( glBufferData )
			PT_INSTALL( glBufferSubData )
			PT_INSTALL( glMapBufferRange )
			PT_INSTALL( glUnmapBuffer )
			PT_INSTALL( glFlushMappedBufferRange )
			PT_INSTALL( glCopyBufferSubData )
			PT_INSTALL( glDrawBuffers )
			PT_INSTALL( glReadBuffer )
			PT_INSTALL( glGenerateMipmap )
		}
#undef PT_INSTALL
	}

	void PT_UnhookAll()
	{
		for( ptHook_t& h : ptHooks )
		{
			if( *h.slot == h.hook )
			{
				*h.slot = *h.real;
			}
		}
		ptHooks.clear();
	}

	void PT_ResetFrame()
	{
		ptFrameText.clear();
		ptFramePasses = ptFrameLoads = ptFrameColorLoads = ptFrameDepthLoads = 0;
		ptFrameLoadMB = ptFrameStoreMB = ptFrameCopyMB = 0;
		ptFrameAnglePasses = 0;
		// the window keeps nothing from the frame before
		ptFrameBuffer_t& win = PT_Lookup( 0 );
		win.att[PT_C0].invalid = win.att[PT_DS].invalid = true;
	}

	// a frame's listing line by line: common->Printf cuts a message at 4094 characters, and a listing with the ANGLE
	// lines of r_passTraceAngle is longer (the x-ray view of erebus3 lost everything after its first window pass)
	void PT_PrintListing( const char* header, const std::string& text )
	{
		common->Printf( "%s\n", header );
		size_t start = 0;
		while( start < text.size() )
		{
			size_t end = text.find( '\n', start );
			if( end == std::string::npos )
			{
				end = text.size();
			}
			common->Printf( "%s\n", text.substr( start, end - start ).c_str() );
			start = end + 1;
		}
	}

	void PT_Report()
	{
		const ptWindow_t& w = ptWin;
		idStr line = va( "Render passes (r_passTrace, %d frames): %d..%d passes a frame, %d..%d LOAD a frame (color %d, depth/stencil %d at most), "
						 "%.1f MB loaded, %.1f MB stored, %.1f MB copied a frame (the attachments' formats)", w.frames, w.minPasses, w.maxPasses,
						 w.minLoads, w.maxLoads, w.maxColorLoads, w.maxDepthLoads, w.loadMB / w.frames, w.storeMB / w.frames, w.copyMB / w.frames );
		if( ptAngle )
		{
			line += " | ANGLE a frame (mean, highest):";
			bool first = true;
			for( ptAngleCounter_t& c : ptAngleCounters )
			{
				if( c.index < 0 )
				{
					continue;
				}
				line += va( "%s %s %.1f %llu", first ? "" : ",", c.name, double( c.sum ) / w.frames, ( unsigned long long )c.max );
				first = false;
				c.sum = c.max = 0;
			}
		}
		common->Printf( "%s\n", line.c_str() );
		if( w.maxLoads > 0 )
		{
			PT_PrintListing( "the passes of the frame with the most LOADs:", w.worstText );
		}
		else if( w.maxPasses != w.minPasses && !ptAngleCalls )
		{
			// what the frames with a pass more than the others draw
			PT_PrintListing( va( "the passes of the frame with the most passes (%d, others %d):", w.maxPasses, w.minPasses ), w.mostText );
		}
		else if( w.maxPasses != ptLastReportedPasses || ptAngleCalls )
		{
			PT_PrintListing( "the passes of a frame:", w.lastText );
		}
		ptLastReportedPasses = w.maxPasses;
	}

	void PT_Begin()
	{
		ptThread = pthread_self();
		ptFrameBuffers.clear();
		ptPass = ptPass_t();
		GLint fb = 0;
		glad_glGetIntegerv( GL_DRAW_FRAMEBUFFER_BINDING, &fb );
		ptDrawFB = ptReadFB = ( GLuint )fb;
		ptViewportW = ptViewportH = 0;
		ptScissorOn = false;
		ptDepthMask = ptColorMask = true;
		ptWin = ptWindow_t();
		ptLastReportedPasses = -1;
		PT_InitAngle();
		ptAngleCalls = ptAngle && r_passTraceAngle.GetBool();
		PT_ResetFrame();
		PT_HookAll();
		ptInstalled = true;
	}
}

/*
=============
R_PassTrace_EndFrame

Right before each swap (GL_BlockingSwapBuffers, after the multi draw queue's last draws): the frame's last pass
ends, every r_passTrace frames the report; the hooks go in and out with the cvar between frames.
=============
*/
static void R_PassTrace_EndFrame()
{
	if( ptInstalled )
	{
		PT_EndPass( "swap" );
		if( ptAngleCalls )
		{
			PT_AngleCall( "the swap", false );
			ptFrameText += va( "  ANGLE began %lld render passes in this frame's calls, the trace %d\n", ptFrameAnglePasses, ptFramePasses );
		}
		if( ptAngle )
		{
			PT_ReadAngle();
		}
		ptWindow_t& w = ptWin;
		if( w.frames == 0 )
		{
			w.minPasses = w.maxPasses = ptFramePasses;
			w.minLoads = w.maxLoads = ptFrameLoads;
		}
		w.frames++;
		w.minPasses = Min( w.minPasses, ptFramePasses );
		w.maxPasses = Max( w.maxPasses, ptFramePasses );
		w.minLoads = Min( w.minLoads, ptFrameLoads );
		w.maxLoads = Max( w.maxLoads, ptFrameLoads );
		w.maxColorLoads = Max( w.maxColorLoads, ptFrameColorLoads );
		w.maxDepthLoads = Max( w.maxDepthLoads, ptFrameDepthLoads );
		w.loadMB += ptFrameLoadMB;
		w.storeMB += ptFrameStoreMB;
		w.copyMB += ptFrameCopyMB;
		if( ptFrameLoads > w.worstLoads )
		{
			w.worstLoads = ptFrameLoads;
			w.worstText = ptFrameText;
		}
		w.lastText = ptFrameText;
		if( ptFramePasses > w.mostPasses )
		{
			w.mostPasses = ptFramePasses;
			w.mostText = ptFrameText;
		}
		if( w.frames >= r_passTrace.GetInteger() )
		{
			PT_Report();
			w = ptWindow_t();
		}
		PT_ResetFrame();
	}
	const bool wanted = r_passTrace.GetInteger() > 0;
	if( ptInstalled && wanted && ptAngle && r_passTraceAngle.GetBool() != ptAngleCalls )
	{
		// the extra hooks go in or out with it
		PT_UnhookAll();
		ptInstalled = false;
	}
	if( wanted != ptInstalled )
	{
		if( wanted )
		{
			PT_Begin();
		}
		else
		{
			PT_UnhookAll();
			ptInstalled = false;
		}
	}
}
