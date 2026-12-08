/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// gl_ngraph.c

#include "quakedef.h"
#include "shader.h"

void Draw_ExpandedString(struct font_s *font, float x, float y, conchar_t *str);
static float timehistory[NET_TIMINGS];
static int findex;

#define NET_GRAPHHEIGHT 32

//#define GRAPHTEX
#ifdef GRAPHTEX
static texid_t	netgraphtexture;	// netgraph texture
static shader_t *netgraphshader;
static	unsigned int ngraph_texels[NET_GRAPHHEIGHT][NET_TIMINGS];
#else
static	struct
{
	unsigned int col;
	float height;
} ngraph[NET_TIMINGS];
#endif

static void R_LineGraph (int x, float h)
{
	int		s;
	unsigned		color;

	s = NET_GRAPHHEIGHT;

	if (h == 10000 || h<0)
	{
		color = 0xff00ffff;	// yellow
		h=fabs(h);
	}
	else if (h == 9999)
		color = 0xff0000ff;	// red
	else if (h == 9998)
		color = 0xffff0000;	// blue
	else
		color = 0xffffffff;	// white

#ifdef GRAPHTEX
	if (h>s)
		h = s;
	
	for (i=0 ; i<h ; i++)
		if (i & 1)
			ngraph_texels[NET_GRAPHHEIGHT - i - 1][x] = color&0xffefefef;
		else
			ngraph_texels[NET_GRAPHHEIGHT - i - 1][x] = color;

	for ( ; i<s ; i++)
		ngraph_texels[NET_GRAPHHEIGHT - i - 1][x] = 0x00000000;
#else
	ngraph[x].col = color;
	if (h > s)
		ngraph[x].height = 1;
	else
		ngraph[x].height = h/(float)s;
#endif
}

/*
==============
R_NetGraph
==============
*/
void R_NetGraph (void)
{
	int		a, x, i;
	float y;
	float pi, po, bi, bo;
	int errorbar;

	vec2_t p[4];
	vec2_t tc[4];
	vec4_t rgba[4];
	extern shader_t *shader_draw_fill;
	conchar_t line[2048];
	float textheight, graphtop;

	float pings, pings_min, pings_max, pingms_stddev, pingfr, dropped, choked, invalid;
	int pingfr_min, pingfr_max;

	x = 0;
	if (r_netgraph.value < 0)
	{
		if (!cl.paused)
			timehistory[++findex&NET_TIMINGSMASK] = (cl.currentpackentities?(cl.currentpackentities->servertime - cl.servertime)*NET_GRAPHHEIGHT*5:0);
		for (a=0 ; a<NET_TIMINGS ; a++)
		{
			i = (findex-a) & NET_TIMINGSMASK;
			R_LineGraph (NET_TIMINGS-1-a, timehistory[i]<0?10000:timehistory[i]);
		}
	}
	else
	{
		float last = 10000;
		CL_CalcNet(r_netgraph.value);
		for (a=0 ; a<NET_TIMINGS ; a++)
		{
			i = (cl.movesequence-a) & NET_TIMINGSMASK;
//			if (packet_latency[i] != 10000)
				last = packet_latency[i];
//			else if (last >= 0)
//				last = -last;
			R_LineGraph (NET_TIMINGS-1-a, last);
		}
	}

	textheight = 4;
#ifdef HAVE_SERVER
	if (sv.state && sv.allocated_client_slots != 1)
		textheight+=2;
#endif
	textheight = ceil(textheight*Font_CharVHeight(font_console)/8)*8;	//might have a small gap underneath

	x =	((vid.width - 320)>>1);	//eww
	x=-x;
	y = vid.height - sb_lines - textheight - NET_GRAPHHEIGHT - 2*8/*box borders*/;

	M_DrawTextBox (x, y, NET_TIMINGS/8, (NET_GRAPHHEIGHT + textheight)/8);
	x = 8;
	if (r_netgraph.ival > 1)
		CL_ShowTrafficUsage(x + NET_TIMINGS + 8, y);
	y += 8; //top border
	graphtop = y+textheight;

	CL_CalcNet2(&pings, &pings_min, &pings_max, &pingms_stddev, &pingfr, &pingfr_min, &pingfr_max, &dropped, &choked, &invalid);
	{
		COM_ParseFunString(CON_WHITEMASK, va("%3.0f%% lost, %3.0f%% choked, %3.0f%% bad", dropped*100, choked*100, invalid*100), line, sizeof(line), false);
		Draw_ExpandedString(font_console, x, y, line);
		y += Font_CharVHeight(font_console);

		COM_ParseFunString(CON_WHITEMASK, va(" ping: %4.1fms %6.2f (%.1f-%.1f)\n", pings*1000, pingms_stddev, pings_min*1000, pings_max*1000), line, sizeof(line), false);
		Draw_ExpandedString(font_console, x, y, line);
		y += Font_CharVHeight(font_console);
	}

	if (NET_GetRates(cls.sockets, &pi, &po, &bi, &bo))
	{
		COM_ParseFunString(CON_WHITEMASK, va("   in: %.1f %.0fb\n", pi, bi), line, sizeof(line), false);
		Draw_ExpandedString(font_console, x, y, line);
		y += Font_CharVHeight(font_console);
		COM_ParseFunString(CON_WHITEMASK, va("  out: %.1f %.0fb   mtu:%u\n", po, bo, cls.netchan.mtu_cur), line, sizeof(line), false);
		Draw_ExpandedString(font_console, x, y, line);
		y += Font_CharVHeight(font_console);
	}
#ifdef HAVE_SERVER
	if (sv.state && sv.allocated_client_slots != 1 && NET_GetRates(svs.sockets, &pi, &po, &bi, &bo))
	{
		COM_ParseFunString(CON_WHITEMASK, va("sv in: %.1f %.0fb\n", pi, bi), line, sizeof(line), false);
		Draw_ExpandedString(font_console, x, y, line);
		y += Font_CharVHeight(font_console);
		COM_ParseFunString(CON_WHITEMASK, va("svout: %.1f %.0fb\n", po, bo), line, sizeof(line), false);
		Draw_ExpandedString(font_console, x, y, line);
		y += Font_CharVHeight(font_console);
	}
#endif

	y = graphtop;	//rounding makes it ugly.

#ifdef GRAPHTEX
	Image_Upload(netgraphtexture, TF_RGBA32, ngraph_texels, NULL, NET_TIMINGS, NET_GRAPHHEIGHT, IF_UIPIC|IF_NOMIPMAP|IF_NOPICMIP);
	R2D_Image(x, y, NET_TIMINGS, NET_GRAPHHEIGHT, 0, 0, 1, 1, netgraphshader);
#else
	Vector2Set(p[2], 0,0);
	Vector2Set(p[3], 0,0);
	Vector4Set(rgba[2], 0,0,0,0);
	Vector4Set(rgba[3], 0,0,0,0);
	errorbar = 1; //first is discontinuous
	for (a=0 ; a<NET_TIMINGS ; a++)
	{
		Vector2Copy(p[3], p[0]);	Vector4Copy(rgba[3], rgba[0]);
		Vector2Copy(p[2], p[1]);	Vector4Copy(rgba[2], rgba[1]);

		Vector2Set(p[2+0], x+a,		y+(1-ngraph[a].height)*NET_GRAPHHEIGHT);
		Vector2Set(p[2+1], x+a,		y+NET_GRAPHHEIGHT);

		Vector2Set(tc[2+0], a/(float)NET_TIMINGS,		(1-ngraph[a].height));
		Vector2Set(tc[2+1], a/(float)NET_TIMINGS,		1);
		Vector4Set(rgba[2+0], ((ngraph[a].col>>0)&0xff)/255.0, ((ngraph[a].col>>8)&0xff)/255.0, ((ngraph[a].col>>16)&0xff)/255.0, ((ngraph[a].col>>24)&0xff)/255.0);
		Vector4Copy(rgba[2+0], rgba[2+1]);

		if (ngraph[a].height==1)
			errorbar = 2;	//this one and the following should be discontiguous
		if (errorbar --> 0)
		{	//if this is a full-height bar, break the smooth curve and just make it discontinuous
			p[0][1] = p[3][1];
			p[1][1] = p[2][1];
			Vector4Copy(rgba[3], rgba[0]);
			Vector4Copy(rgba[2], rgba[1]);
		}

		if (a)
			R2D_Image2dQuad((const vec2_t*)p, (const vec2_t*)tc, (const vec4_t*)rgba, shader_draw_fill);
	}
#endif
}

void R_FrameTimeGraph (float frametime, float scale)
{
	float bias = 0, h, lh;
	int		a, b, x, i, y;

	struct{
		vec2_t xy[4];
		vec2_t tc[4];
		vec4_t rgba[4];
	} g[3];
	extern shader_t *shader_draw_fill;

	conchar_t line[128];
	int textheight;
	float minv=FLT_MAX, maxv=FLT_MIN, avg=0, dev=0;

	static struct
	{
		float time[countof(g)];
	} history[NET_TIMINGS];
	static unsigned int findex;

#ifdef LOADERTHREAD
	extern int com_hadwork[WG_COUNT];
#endif
	extern double r_loaderstalltime;
#ifdef HAVE_SERVER
	extern double server_frametime;
#endif

	history[findex&NET_TIMINGSMASK].time[0] = max(0,frametime);	//server band
#ifdef HAVE_SERVER
	frametime -= server_frametime; server_frametime = 0;
#endif

	history[findex&NET_TIMINGSMASK].time[1] = max(0,frametime);	//stalls band
	frametime -= r_loaderstalltime; r_loaderstalltime = 0;

	history[findex&NET_TIMINGSMASK].time[2] = max(0,frametime);	//client band (max is needed because we might have been failing to clear the other timers)

	findex++;

#ifdef LOADERTHREAD
	if (com_hadwork[WG_MAIN])
	{	//recolour the graph red if the main thread processed something from a worker.
		//show three, because its not so easy to see when its whizzing past.
		com_hadwork[WG_MAIN] = 0;
//		history[(findex-1)&NET_TIMINGSMASK].col = 0xff0000ff;
//		history[(findex-2)&NET_TIMINGSMASK].col = 0xff0000ff;
//		history[(findex-3)&NET_TIMINGSMASK].col = 0xff0000ff;
	}
#endif

	x = 0;
	for (a=0 ; a<NET_TIMINGS ; a++)
	{
		avg     += history[a].time[0];
		if (minv > history[a].time[0])
			minv = history[a].time[0];
		if (maxv < history[a].time[0])
			maxv = history[a].time[0];
	}
	if (!scale)
	{
		bias = minv;
		scale = NET_GRAPHHEIGHT/(maxv-minv);
	}
	else
		scale *= 1000;
	avg/=a;
	for (a = 0; a < NET_TIMINGS; a++)
		dev += 1000*1000*(history[a].time[0] - avg)*(history[a].time[0] - avg);
	dev /= a;
	dev = sqrt(dev);


	x =	((vid.width - 320)>>1);
	x=-x;

	textheight = 4;
	textheight = ceil(textheight*Font_CharVHeight(font_console)/8)*8;	//might have a small gap underneath

	y = vid.height - sb_lines - 16 - NET_GRAPHHEIGHT - textheight;

	M_DrawTextBox (x, y, NET_TIMINGS/8, (textheight + NET_GRAPHHEIGHT)/8);
	x=8;
	y += 8;

	COM_ParseFunString(CON_WHITEMASK, va("mean: %.3ffps (%.3fms)", 1/avg, 1000*avg), line, sizeof(line), false);
	Draw_ExpandedString(font_console, x, y, line);
	y += Font_CharVHeight(font_console);
	COM_ParseFunString(CON_WHITEMASK, va("fastest: %.3ffps (%.3fms)", 1/minv, 1000*minv), line, sizeof(line), false);
	Draw_ExpandedString(font_console, x, y, line);
	y += Font_CharVHeight(font_console);
	COM_ParseFunString(CON_WHITEMASK, va("slowest: %.3ffps (%.3fms)", 1/maxv, 1000*maxv), line, sizeof(line), false);
	Draw_ExpandedString(font_console, x, y, line);
	y += Font_CharVHeight(font_console);
	COM_ParseFunString(CON_WHITEMASK, va("deviation: %.3fms (max %.3fms)", dev, (maxv-minv)*1000/2), line, sizeof(line), false);
	Draw_ExpandedString(font_console, x, y, line);
	y += Font_CharVHeight(font_console);

	for (b = 0; b < countof(g); b++)
	{
		Vector2Set(g[b].xy[2], 0,0);
		Vector2Set(g[b].xy[3], 0,0);
	}
	for (a=0 ; a<4 ; a++)
	{
		Vector4Set(g[0].rgba[a], 1.0,0.1,0.1,1.0);	//server = red
		Vector4Set(g[1].rgba[a], 0.1,1.0,0.1,1.0);	//lightmap/stalls = green
		Vector4Set(g[2].rgba[a], 1.0,1.0,1.0,1.0);	//client/other = white.
	}

	for (a=0 ; a<NET_TIMINGS ; a++)
	{
		i = (findex-NET_TIMINGS+a)&(NET_TIMINGS-1);
		lh = NET_GRAPHHEIGHT;
		for (b = countof(g); b-- > 0; lh = h)
		{
			h = (history[i].time[b]-bias) * scale;

			if (h > NET_GRAPHHEIGHT)
				h = NET_GRAPHHEIGHT;
			h = (NET_GRAPHHEIGHT-h);

			Vector2Copy(g[b].xy[3], g[b].xy[0]);	Vector4Copy(g[b].rgba[3], g[b].rgba[0]);
			Vector2Copy(g[b].xy[2], g[b].xy[1]);	Vector4Copy(g[b].rgba[2], g[b].rgba[1]);

			Vector2Set(g[b].xy[2+0], x+a,		y+h);
			Vector2Set(g[b].xy[2+1], x+a,		y+lh);

			Vector2Set(g[b].tc[2+0], x/(float)NET_TIMINGS,		(NET_GRAPHHEIGHT-h)/NET_GRAPHHEIGHT);
			Vector2Set(g[b].tc[2+1], x/(float)NET_TIMINGS,		1);

			if (a && (h!=lh || g[b].xy[0][1]!=g[b].xy[1][1]))
				R2D_Image2dQuad((const vec2_t*)g[b].xy, (const vec2_t*)g[b].tc, (const vec4_t*)g[b].rgba, shader_draw_fill);
		}
	}
}

void R_NetgraphInit(void)
{
#ifdef GRAPHTEX
	TEXASSIGN(netgraphtexture, Image_CreateTexture("***netgraph***", NULL, IF_UIPIC|IF_NOMIPMAP|IF_CLAMP));
	netgraphshader = R_RegisterShader("netgraph", SUF_NONE,
		"{\n"
			"program default2d\n"
			"{\n"
				"map $diffuse\n"
				"blendfunc blend\n"
			"}\n"
		"}\n"
		);
	netgraphshader->defaulttextures->base = netgraphtexture;
#endif
}

//FTESurf Patch 1901: net_graph, a Counter-Strike: Source style overlay (ENGINE_PATCHES.md has the why).
//One column per server packet, recorded where the client accepts it; quads and text are rebuilt only when
//a packet arrived (text 4x a second), each frame re-submits them. Jitter is RFC 3550's, from server stamps.
extern shader_t *shader_draw_fill_trans;
#define NG_RING		512		//power of two; the most columns drawn
#define NG_GAPMAX	64		//lost/choked columns one gap may add; a longer gap restarts the graph
enum {NGC_PACKET, NGC_LOST, NGC_CHOKE};
enum {NG_FPS, NG_TIMING, NG_TRAFFIC_IN, NG_BANDWIDTH_IN, NG_TRAFFIC_OUT, NG_BANDWIDTH_OUT, NG_LABEL_NET, NG_LABEL_FRAME, NG_LINES};
typedef struct
{
	double at;		//realtime of the read (lost/choked: of the packet that revealed them)
	float ping;		//ms, round trip of the newest move it acknowledged; <0 unknown
	float dev;		//ms, |arrival gap - stamp gap|; <0 unknown
	float frame;	//ms, slowest frame since the previous packet; <0 not drawn yet
	int kind;
} ngcol_t;
typedef struct {vec2_t xy[4]; vec4_t rgba[4];} ngquad_t;
#define NG_MAXQUADS (NG_RING*4 + 8)
static struct
{
	qboolean active;
	ngcol_t col[NG_RING];
	unsigned int n;			//columns written
	unsigned int framefill;	//first column whose frame is not known yet
	unsigned int packets;	//packets recorded
	int inseq, ackseq, choke;
	float ping;
	double lastat, stamp, stampat;
	qboolean havestamp;
	float jitter;

	double lastdraw;
	float fpend;

	double nexttext;
	struct {double t; unsigned int in, out;} rate[8];
	int rates;
	conchar_t text[NG_LINES][192], shadow[NG_LINES][192];
	float textw, textwat, inwidth, labelw[2];
	float netscale, framescale, median, colmedian;	//median frame (P801), median frame bar

	qboolean dirty;
	float lw, lh, lch;		//layout the quads were built for
	int lmode, lpos, lheight, show;
	ngquad_t q[NG_MAXQUADS];
	int nq;
	float x, y[NG_LINES];	//text left; text baselines and lane tops
} ng;

static float NG_Tick(void)
{
	float t = movevars.ticrate;
	if (!(t > 0))
		t = atof(InfoBuf_ValueForKey(&cl.serverinfo, "pm_ticrate"));
	return (t > 0.0005 && t < 1) ? t : 0;
}

static void NG_Push(int kind, float ping, float dev)
{
	ngcol_t *c = &ng.col[ng.n & (NG_RING-1)];
	c->at = realtime;
	c->kind = kind;
	c->ping = ping;
	c->dev = dev;
	c->frame = -1;
	ng.n++;
}

//cl_parse.c, svc_chokecount: the server held back this many packets before the one being read
void CL_NetGraph_Choke(int count)
{
	if (ng.active)
		ng.choke += count;
}

//cl_main.c, once for each sequenced server packet the netchan accepted, after it is parsed
void CL_NetGraph_Packet(void)
{
	int seq = cls.netchan.incoming_sequence, gap, choked, i;
	float dev = -1, tick, d;
	double ds, now = Sys_DoubleTime();	//the read itself: the client polls up to 3 times a frame
	outframe_t *f;

	if (!net_graph.ival || cls.demoplayback || cls.state < ca_connected)
	{
		ng.active = false;
		return;
	}
	if (!ng.active || seq <= ng.inseq || seq - ng.inseq > NG_GAPMAX || realtime - ng.lastat > 2)
	{	//turned on, a new connection, or a stall (a load): start again rather than paint it as loss
		memset(ng.col, 0, sizeof(ng.col));
		ng.n = ng.framefill = ng.packets = 0;
		ng.havestamp = false;
		ng.jitter = 0;
		ng.choke = 0;
		ng.rates = 0;
		ng.ackseq = cl.lastackedmovesequence;
		ng.ping = -1;
		ng.active = true;
		gap = 0;
	}
	else
		gap = seq - ng.inseq - 1;

	/* QW replies use the incoming command sequence. Reported choke is part
	 * of the sequence gap, not additional missing packets. */
	choked = bound(0, ng.choke, gap);
	for (i = 0; i < gap - choked; i++)
		NG_Push(NGC_LOST, -1, -1);
	for (i = 0; i < choked; i++)
		NG_Push(NGC_CHOKE, -1, -1);
	ng.choke = 0;

	if (cl.lastackedmovesequence != ng.ackseq)
	{
		ng.ackseq = cl.lastackedmovesequence;
		f = &cl.outframes[ng.ackseq & UPDATE_MASK];
		if (f->latency >= 0 && f->latency < 5)
			ng.ping = f->latency * 1000;
	}

	if (ng.havestamp && cl.gametime > ng.stamp)
	{
		ds = cl.gametime - ng.stamp;
		tick = NG_Tick();
		if (tick)
			ds = tick * floor(ds / tick + 0.5);
		d = ((now - ng.stampat) - ds) * 1000;
		dev = fabs(d);
		ng.jitter += (dev - ng.jitter) / 16;
	}
	if (!ng.havestamp || cl.gametime != ng.stamp)
	{
		ng.stamp = cl.gametime;
		ng.stampat = now;
		ng.havestamp = true;
	}

	NG_Push(NGC_PACKET, ng.ping, dev);
	ng.packets++;
	ng.inseq = seq;
	ng.lastat = realtime;
}

static const char *NG_Colour(float v, float good, float bad)
{	//green, yellow, red; good < bad means lower is better
	if (good < bad ? v < good : v >= good)
		return "^x6e6";
	if (good < bad ? v < bad : v >= bad)
		return "^xed4";
	return "^xf66";
}
static const char *NG_Num(float v, int decimals)
{
	if (decimals && fabs(v - floor(v + 0.5)) < 0.05)
		decimals = 0;
	return va("%.*f", decimals, v);
}
static float NG_Nice(float v, const float *steps, int count)
{
	int i;
	for (i = 0; i < count; i++)
		if (steps[i] >= v)
			return steps[i];
	return steps[count-1];
}
static void NG_Parse(int line, const char *s)
{
	conchar_t *e = COM_ParseFunString(CON_WHITEMASK, s, ng.text[line], sizeof(ng.text[line]), false), *o, *c;
	for (c = ng.text[line], o = ng.shadow[line]; c < e; c++, o++)
	{	//the same glyphs in black, drawn a pixel down and right: legible on a white sky with no backdrop
		if (*c & CON_RICHFORECOLOUR)
			*o = (*c & ~CON_RICHFOREMASK) | CON_RICHFORECOLOUR;
		else
			*o = *c & ~(CON_FGMASK|CON_HALFALPHA);
	}
	*o = 0;
}
static void NG_FormatBandwidth(char *text, size_t size, float bytes)
{
	if (!(bytes >= 0) || !isfinite(bytes))
		Q_snprintfz(text, size, "--");
	else
		Q_snprintfz(text, size, "%.2f kB/s", bytes / 1000.0);
}

static void NG_BuildBandwidth(void)
{
	float pi, po, bi, bo;
	char in[48], out[48];

	//Use the same measured client-socket byte rates as cl_status. During
	//demo playback these counters include decoded demo bytes, not socket traffic.
	if (cls.demoplayback || !NET_GetRates(cls.sockets, &pi, &po, &bi, &bo))
		bi = bo = -1;
	NG_FormatBandwidth(in, sizeof(in), bi);
	NG_FormatBandwidth(out, sizeof(out), bo);
	NG_Parse(NG_BANDWIDTH_IN, va("^xbbbIn: ^xfff%s   ", in));
	NG_Parse(NG_BANDWIDTH_OUT, va("^xbbbOut: ^xfff%s", out));
}

static float NG_Width(int line)
{
	int px, py, w;
	conchar_t *e;
	for (e = ng.text[line]; *e; e++)
		;
	Font_BeginString(font_console, 0, 0, &px, &py);
	w = Font_LineWidth(ng.text[line], e);
	Font_EndString(font_console);
	return w * (float)vid.width / vid.rotpixelwidth;
}

static float NG_Widest(int a, int b)
{
	float wa = NG_Width(a), wb = NG_Width(b);
	return max(wa, wb);
}

static int NG_FloatCompare(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}
static void NG_BuildText(void)
{
	static float bars[NG_RING];
	int nbars = 0;
	static const float netsteps[] = {20, 30, 50, 75, 100, 150, 200, 300, 500, 1000};
	static const float framesteps[] = {2, 5, 10, 15, 20, 30, 50, 100, 200, 500, 1000};
	float fps1, low1, low01, tick, ping = 0, allping = 0, in = -1, out = -1, loss = 0, choke = 0, w, ratew, dt;
	int i, n = 0, alln = 0, lost = 0, got = 0, choked = 0, old;
	char line[512];
	ngcol_t *c;

	//line one
	if (R_FrameTime_Lows(&fps1, &low1, &low01, &ng.median))
		Q_snprintfz(line, sizeof(line), "^xbbbFPS: %s%.0f   ^xbbb1%% Lows: %s%.0f   ^xbbb0.1%% Lows: %s%.0f",
			NG_Colour(fps1, 120, 60), fps1, NG_Colour(low1, 120, 60), low1, NG_Colour(low01, 120, 60), low01);
	else
	{
		ng.median = 0;
		Q_snprintfz(line, sizeof(line), "^xbbbFPS: ^xfff--   ^xbbb1%% Lows: ^xfff--   ^xbbb0.1%% Lows: ^xfff--");
	}
	NG_Parse(NG_FPS, line);

	//rates over the last second, from snapshots taken here
	memmove(&ng.rate[1], &ng.rate[0], sizeof(ng.rate[0]) * (countof(ng.rate)-1));
	ng.rate[0].t = realtime;
	ng.rate[0].in = ng.packets;
	ng.rate[0].out = cls.netchan.outgoing_sequence;
	ng.rates = min(ng.rates+1, (int)countof(ng.rate));
	old = min(ng.rates-1, 4);
	dt = ng.rate[0].t - ng.rate[old].t;
	if (old && dt > 0.1)
	{
		in = (ng.rate[0].in - ng.rate[old].in) / dt;
		out = (ng.rate[0].out - ng.rate[old].out) / dt;
	}

	//ping over the last second, loss and choke over the drawn columns
	for (i = 0; i < (ng.show ? ng.show : 200) && i < (int)ng.n; i++)
	{
		c = &ng.col[(ng.n - 1 - i) & (NG_RING-1)];
		if (c->kind == NGC_LOST)
			lost++;
		else if (c->kind == NGC_CHOKE)
			choked++;
		else if (c->kind == NGC_PACKET)
		{
			got++;
			if (c->frame >= 0)
				bars[nbars++] = c->frame;
			if (c->ping >= 0)
			{
				allping += c->ping;
				alln++;
				if (c->at >= realtime - 1)
				{
					ping += c->ping;
					n++;
				}
			}
		}
	}
	if (got + lost + choked)
	{
		loss = lost * 100.0f / (got + lost + choked);
		choke = choked * 100.0f / (got + lost + choked);
	}
	tick = NG_Tick();
	{
		char pings[32], jits[32], ticks[32], outs[32], ins[32];
		if (ng.active && n)
			Q_snprintfz(pings, sizeof(pings), "%s%.0f ms", NG_Colour(ping/n, 60, 120), ping/n);
		else
			Q_snprintfz(pings, sizeof(pings), "^xfff--");
		if (ng.active && ng.havestamp)	//arrivals are read once a frame, so about a third of a frame is the floor
			Q_snprintfz(jits, sizeof(jits), "%s%.1f ms", NG_Colour(ng.jitter, max(ng.median, (tick ? tick : 0.015) * 250), max(ng.median * 2, (tick ? tick : 0.015) * 500)), ng.jitter);
		else
			Q_snprintfz(jits, sizeof(jits), "^xfff--");
		if (tick)
			Q_snprintfz(ticks, sizeof(ticks), "^x6df%s", NG_Num(1/tick, 1));
		else
			Q_snprintfz(ticks, sizeof(ticks), "^xfff--");
		if (out >= 0)
			Q_snprintfz(outs, sizeof(outs), "^xfff%.1f pps", out);
		else
			Q_snprintfz(outs, sizeof(outs), "^xfff--");
		if (in >= 0 && ng.active)	//fewer replies observed than the nominal tick rate
			Q_snprintfz(ins, sizeof(ins), "%s%.1f pps", (tick && in < 0.9/tick) ? "^xed4" : "^xfff", in);
		else
			Q_snprintfz(ins, sizeof(ins), "^xfff--");
		NG_Parse(NG_TIMING, va("^xbbbPing: %s   ^xbbbJitter: %s   ^xbbbTick: %s", pings, jits, ticks));
		NG_Parse(NG_TRAFFIC_IN, va("^xbbbIn: %s   ", ins));
		NG_Parse(NG_TRAFFIC_OUT, va("^xbbbOut: %s   ^xbbbLoss: %s%.1f%%   ^xbbbChoke: %s%.1f%%",
			outs, NG_Colour(loss, 0.01, 2), loss, NG_Colour(choke, 0.01, 2), choke));
	}
	NG_BuildBandwidth();

	//lane scales: twice the drawn packets' mean round trip; three times the median frame (as r_frametime)
	ng.netscale = NG_Nice(alln ? max(allping/alln * 2, allping/alln + 20) : 20, netsteps, countof(netsteps));
	//each bar is the worst of the frames between two packets, so bars compare with the median bar
	if (nbars)
	{
		qsort(bars, nbars, sizeof(bars[0]), NG_FloatCompare);
		ng.colmedian = bars[nbars/2];
	}
	else
		ng.colmedian = ng.median;
	ng.framescale = NG_Nice(ng.colmedian > 0 ? ng.colmedian * 3 : 20, framesteps, countof(framesteps));
	NG_Parse(NG_LABEL_NET, va("^xbbbnet ^xfff%g ms", ng.netscale));
	NG_Parse(NG_LABEL_FRAME, va("^xbbbframe ^xfff%g ms", ng.framescale));

	//Use the same Out column on both rows, even with proportional fonts.
	ng.inwidth = NG_Widest(NG_TRAFFIC_IN, NG_BANDWIDTH_IN);
	ratew = ng.inwidth + NG_Widest(NG_TRAFFIC_OUT, NG_BANDWIDTH_OUT);
	//the block's width grows at once and shrinks after 3 s, so the text does not shuffle as digits change
	w = NG_Widest(NG_FPS, NG_TIMING);
	w = max(w, ratew);
	if (w >= ng.textw || realtime - ng.textwat > 3)
	{
		ng.textw = w;
		ng.textwat = realtime;
	}
	ng.labelw[0] = NG_Width(NG_LABEL_NET);
	ng.labelw[1] = NG_Width(NG_LABEL_FRAME);
}

static void NG_Quad(float x, float y, float w, float h, float r, float g, float b, float a)
{
	ngquad_t *q;
	if (ng.nq >= NG_MAXQUADS)
		return;
	q = &ng.q[ng.nq++];
	Vector2Set(q->xy[0], x, y);
	Vector2Set(q->xy[1], x+w, y);
	Vector2Set(q->xy[2], x+w, y+h);
	Vector2Set(q->xy[3], x, y+h);
	Vector4Set(q->rgba[0], r, g, b, a);
	Vector4Copy(q->rgba[0], q->rgba[1]);
	Vector4Copy(q->rgba[0], q->rgba[2]);
	Vector4Copy(q->rgba[0], q->rgba[3]);
}

//one pass for the shadows, then one for the colours, so a shadow never covers its neighbour
static void NG_BuildQuads(float gx, float colw, float dot)
{
	int pass, i, mode = net_graph.ival, show = ng.show;
	unsigned int k;
	float sh, x, y, v, h, r, g, b, a, lane[2], laneh[2], tick = NG_Tick() * 1000;
	ngcol_t *c;

	ng.nq = 0;
	lane[0] = ng.y[NG_LABEL_NET];
	laneh[0] = ng.lch * 4;
	lane[1] = ng.y[NG_LABEL_FRAME];
	laneh[1] = ng.lch * 3;
	for (pass = 0; pass < 2; pass++)
	{
		sh = pass ? 0 : 1;
		//baselines
		for (i = 0; i < (mode >= 3 ? 2 : 1); i++)
		{
			if (pass)
				NG_Quad(gx, lane[i] + laneh[i], show * colw, 1, 1, 1, 1, 0.3);
			else
				NG_Quad(gx+1, lane[i] + laneh[i] + 1, show * colw, 1, 0, 0, 0, 0.5);
		}
		for (i = 0; i < show; i++)
		{
			k = ng.n - show + i;
			if (ng.n < (unsigned int)show && i < show - (int)ng.n)
				continue;	//not filled yet: the newest are always at the right edge
			c = &ng.col[k & (NG_RING-1)];
			x = gx + i * colw + sh;

			//network lane
			if (c->kind == NGC_LOST || c->kind == NGC_CHOKE)
			{
				if (pass)
				{
					if (c->kind == NGC_LOST)
						NG_Quad(x, lane[0], colw, laneh[0], 1, 0.3, 0.3, 0.9);
					else
						NG_Quad(x, lane[0], colw, laneh[0], 1, 0.85, 0.25, 0.9);
				}
				else
					NG_Quad(x, lane[0] + sh, colw, laneh[0], 0, 0, 0, 0.5);
			}
			else if (c->ping >= 0)
			{
				v = c->ping / ng.netscale;
				if (v > 1)
				{
					v = 1;
					r = 1, g = 0.3, b = 0.3;	//off the top: a spike
				}
				else if (c->dev > max(tick ? tick : 15, ng.median * 2))
					r = 1, g = 0.55, b = 0.2;	//more than a tick early or late
				else if (c->dev > max((tick ? tick : 15) * 0.25, ng.median))
					r = 0.95, g = 0.85, b = 0.3;	//irregular past what reading once a frame explains
				else
					r = 0.35, g = 0.9, b = 1;
				y = lane[0] + (1 - v) * (laneh[0] - dot);
				if (pass)
					NG_Quad(x, y, colw, dot, r, g, b, 1);
				else
					NG_Quad(x, y + sh, colw, dot, 0, 0, 0, 0.6);
			}

			//frame lane
			if (mode >= 3 && c->frame >= 0)
			{
				h = min(c->frame / ng.framescale, 1) * laneh[1];
				h = max(h, 1);
				if (ng.colmedian > 0 && c->frame > ng.colmedian * 2.5)
					r = 1, g = 0.3, b = 0.3, a = 0.95;	//a stutter, r_frametime's rule
				else if (ng.colmedian > 0 && c->frame > ng.colmedian * 1.5)
					r = 0.95, g = 0.85, b = 0.3, a = 0.95;
				else
					r = 0.35, g = 0.85, b = 0.35, a = 0.9;
				if (pass)
					NG_Quad(x, lane[1] + laneh[1] - h, colw, h, r, g, b, a);
				else
					NG_Quad(x, lane[1] + laneh[1] - h + sh, colw, h, 0, 0, 0, 0.5);
			}
		}
	}
}

//SCR_DrawTwoDimensional, every rendered frame while connected
static void NG_DrawText(int line, float x, float y)
{
	Draw_ExpandedString(font_console, x+1, y+1, ng.shadow[line]);
	Draw_ExpandedString(font_console, x, y, ng.text[line]);
}

void R_NetGraphOverlay(void)
{
	static const vec2_t tc[4];
	double now;
	extern cvar_t show_fps, show_fps_x, show_fps_y;
	float ch, colw, dot, gx, right, blockw, bottom, y;
	int i, mode, pos, height, show;
	unsigned int k;

	mode = bound(0, net_graph.ival, 3);
	if (!mode || cls.state != ca_active || !font_console)
	{
		ng.lastdraw = 0;
		return;
	}

	//the slowest frame since the last packet goes to the packets read since the last draw
	now = Sys_DoubleTime();
	if (ng.lastdraw)
		ng.fpend = max(ng.fpend, (now - ng.lastdraw) * 1000);
	ng.lastdraw = now;
	if (ng.n - ng.framefill > NG_RING)
		ng.framefill = ng.n - NG_RING;
	if (ng.framefill != ng.n)
	{
		for (k = ng.framefill; k != ng.n; k++)
			ng.col[k & (NG_RING-1)].frame = ng.fpend;
		ng.framefill = ng.n;
		ng.fpend = 0;
		ng.dirty = true;
	}

	if (realtime >= ng.nexttext || realtime < ng.nexttext - 1)
	{
		NG_BuildText();
		ng.nexttext = realtime + 0.25;
		ng.dirty = true;
	}

	//layout: graph at the bottom, text above it, all against net_graphpos's edge
	ch = Font_CharVHeight(font_console);
	pos = net_graphpos.ival;
	height = net_graphheight.ival;
	colw = max(1, floor(ch / 8));
	dot = max(2, floor(ch / 8));
	blockw = max(ng.textw, 64 * colw);
	show = bound(64, (int)ceil(blockw / colw), NG_RING);	//the graph spans the text
	if (ch != ng.lch || vid.width != ng.lw || vid.height != ng.lh || mode != ng.lmode || pos != ng.lpos || height != ng.lheight || show != ng.show)
		ng.dirty = true;
	ng.show = show;
	ng.lch = ch;
	ng.lw = vid.width;
	ng.lh = vid.height;
	ng.lmode = mode;
	ng.lpos = pos;
	ng.lheight = height;
	blockw = max(ng.textw, show * colw);
	if (pos == 3)
		right = 8 + max(ng.labelw[0], ng.labelw[1]) + 6 + blockw;
	else if (pos == 2)
		right = (vid.width + blockw) / 2;
	else
		right = vid.width - 8;
	gx = right - blockw;
	bottom = vid.height - bound(0, height, vid.height/2);
	if (show_fps.ival && show_fps_y.value < 0 && (pos == 1 ? show_fps_x.value < 0 : pos == 3 ? show_fps_x.value >= 0 : 0))
		bottom -= ch * 1.5;	//show_fps's counter is in that corner
	y = bottom;
	if (mode >= 3)
		y -= ng.lch * 3 + 4;
	ng.y[NG_LABEL_FRAME] = y;
	if (mode >= 2)
		y -= ng.lch * 4 + 4;
	ng.y[NG_LABEL_NET] = y;
	ng.y[NG_BANDWIDTH_IN] = y - ch - 2;
	for (i = NG_TRAFFIC_IN; i >= NG_FPS; i--)
		ng.y[i] = ng.y[i+1] - ch;
	ng.x = right - blockw;

	if (mode >= 2)
	{
		if (ng.dirty)
			NG_BuildQuads(gx, colw, dot);
		for (i = 0; i < ng.nq; i++)
			R2D_Image2dQuad((const vec2_t*)ng.q[i].xy, tc, (const vec4_t*)ng.q[i].rgba, shader_draw_fill_trans);
	}
	ng.dirty = false;

	for (i = NG_FPS; i <= NG_BANDWIDTH_IN; i++)
		NG_DrawText(i, ng.x, ng.y[i]);
	NG_DrawText(NG_TRAFFIC_OUT, ng.x + ng.inwidth, ng.y[NG_TRAFFIC_IN]);
	NG_DrawText(NG_BANDWIDTH_OUT, ng.x + ng.inwidth, ng.y[NG_BANDWIDTH_IN]);
	for (i = 0; i < mode - 1; i++)
	{	//the lane's scale, left of its top
		int label = NG_LABEL_NET + i;
		NG_DrawText(label, gx - 6 - ng.labelw[i], ng.y[label]);
	}
	R2D_ImageColours(1, 1, 1, 1);
}

#include "../client/cl_netcapture.inc"
