// P2108: passive 30-second client capture, independent of HUD/cvar state.
// No transport, identifiers, packet payloads or filesystem access in this recorder.
#define NC_SECS 30
#define NC_SPAN 2
#define NC_BINS (NC_SECS / NC_SPAN)

static struct
{
	qboolean active, finished;
	double start, read, frame, stamp, stampread;
	int inseq, outseq, ackseq;
	unsigned int firstinbytes, firstoutbytes, inbytes, outbytes;
	unsigned int choke;
	struct nc_bin_s
	{
		unsigned int in, out, gap, choke, rtts, devs, frames, slow25, slow50, predicts;
		double rttsum, devsum, framesum, predsum, idle;
		float rttmax, readmax, framemax, predmax;
	} bin[NC_BINS];
	char text[3200];
} nc;

qboolean CL_NetCapture_Active(void)
{
	return nc.active && !nc.finished;
}

void CL_NetCapture_Clear(void)
{
	nc.active = false;
	nc.text[0] = 0;
}

static struct nc_bin_s *NC_Bin(double now)
{
	double age = now - nc.start;
	if (!CL_NetCapture_Active() || age < 0)
		return NULL;
	if (age >= NC_SECS)
	{
		// Stop collecting even if the VM isn't drawing or no longer polls us.
		nc.finished = true;
		return NULL;
	}
	return &nc.bin[(int)(age / NC_SPAN)];
}

void CL_NetCapture_Choke(unsigned int count)
{
	if (CL_NetCapture_Active())
		nc.choke += count;
}

void CL_NetCapture_Packet(void)
{
	struct nc_bin_s *b;
	double now, stamp, ds;
	float ms;
	int seq, gap;
	unsigned int matched;
	if (!CL_NetCapture_Active())
		return;
	now = Sys_DoubleTime();
	b = NC_Bin(now);
	if (!b)
		return;

	seq = cls.netchan.incoming_sequence;
	gap = seq > nc.inseq ? seq - nc.inseq - 1 : 0;
	matched = min(nc.choke, (unsigned int)gap);
	b->choke += matched;
	b->gap += gap - matched;
	nc.inseq = seq;
	nc.choke = 0;
	b->in++;
	nc.inbytes = cls.netchan.bytesin;
	// Use time since pressing Start until first reply; this also exposes a silent start.
	b->readmax = max(b->readmax, (now - nc.read) * 1000);
	nc.read = now;

	if (cl.lastackedmovesequence != nc.ackseq)
	{
		nc.ackseq = cl.lastackedmovesequence;
		ms = cl.outframes[nc.ackseq & UPDATE_MASK].latency * 1000;
		if (ms >= 0 && ms < 5000)
		{
			b->rtts++;
			b->rttsum += ms;
			b->rttmax = max(b->rttmax, ms);
		}
	}
	stamp = cl.gametime;
	if (nc.stampread && stamp > nc.stamp)
	{
		float tick = NG_Tick();
		ds = stamp - nc.stamp;
		if (tick)
			ds = tick * floor(ds / tick + 0.5);
		b->devsum += fabs(now - nc.stampread - ds) * 1000;
		b->devs++;
	}
	if (!nc.stampread || stamp != nc.stamp)
	{
		nc.stamp = stamp;
		nc.stampread = now;
	}
}

void CL_NetCapture_Frame(double now, qboolean idle)
{
	struct nc_bin_s *b = NC_Bin(now);
	double ms = (now - nc.frame) * 1000;
	int out = cls.netchan.outgoing_sequence;
	if (!b)
		return;
	b->out += out > nc.outseq ? out - nc.outseq : 0;
	nc.outseq = out;
	nc.outbytes = cls.netchan.bytesout;
	// A silent tail matters even if no next packet arrives within 30 seconds.
	b->readmax = max(b->readmax, (now - nc.read) * 1000);
	if (nc.frame && ms > 0)
	{
		if (idle)
			b->idle += ms;
		else
		{
			b->frames++;
			b->framesum += ms;
			b->framemax = max(b->framemax, ms);
			b->slow25 += ms >= 25;
			b->slow50 += ms >= 50;
		}
	}
	nc.frame = now;
}

void CL_NetCapture_Prediction(double now, double elapsed)
{
	struct nc_bin_s *b = NC_Bin(now);
	if (b && elapsed >= 0)
	{
		b->predicts++;
		b->predsum += elapsed * 1000;
		b->predmax = max(b->predmax, elapsed * 1000);
	}
}

static void NC_Format(void)
{
	int i;
	unsigned int bytesin = nc.inbytes - nc.firstinbytes;
	unsigned int bytesout = nc.outbytes - nc.firstoutbytes;
	Q_snprintfz(nc.text, sizeof(nc.text),
		"Net capture v1: %ds passive QW, tick %.2f Hz, netchan %u B in / %u B out\n"
		"Counts per %ds; times in ms. Gaps are unexplained reply sequences, not directional UDP loss.\n"
		"RTT from new move ACKs; dev and peak gap from engine reads, not wire timestamps. -1 = no sample.\n"
		"s: rx tx-seq gaps choke | RTT n avg max; dev avg; read gap max | frames n avg max >=25 >=50 idle | predict calls avg max\n",
		NC_SECS, NG_Tick() ? 1 / NG_Tick() : 0, bytesin, bytesout, NC_SPAN);
	for (i = 0; i < NC_BINS; i++)
	{
		const struct nc_bin_s *b = &nc.bin[i];
		Q_strncatz(nc.text, va("%2d: %u %u %u %u | %u %.1f %.1f; %.1f; %.1f | %u %.2f %.2f %u %u %.0f | %u %.2f %.2f\n",
			i * NC_SPAN, b->in, b->out, b->gap, b->choke,
			b->rtts, b->rtts ? b->rttsum / b->rtts : -1.0, b->rtts ? b->rttmax : -1.0,
			b->devs ? b->devsum / b->devs : -1.0, b->readmax > 0 ? b->readmax : -1.0,
			b->frames, b->frames ? b->framesum / b->frames : -1.0, b->frames ? b->framemax : -1.0,
			b->slow25, b->slow50, b->idle, b->predicts,
			b->predicts ? b->predsum / b->predicts : -1.0, b->predicts ? b->predmax : -1.0), sizeof(nc.text));
	}
}

// Called only by CSQC. Start, poll and discard. Done returns bounded plain text;
// the VM owns consent, context, upload and acknowledgement.
const char *CL_NetCapture_Query(int action)
{
	if (action == 2)
	{
		CL_NetCapture_Clear();
		return "";
	}
	if (action == 1)
	{
		if (nc.active)
			return "recording";
		if (cls.state != ca_active || cls.protocol != CP_QUAKEWORLD || cls.demoplayback ||
			NET_IsLoopBackAddress(&cls.netchan.remote_address))
			return "unavailable";
		memset(&nc, 0, sizeof(nc));
		nc.active = true;
		nc.read = nc.start = Sys_DoubleTime();
		nc.inseq = cls.netchan.incoming_sequence;
		nc.outseq = cls.netchan.outgoing_sequence;
		nc.ackseq = cl.lastackedmovesequence;
		nc.inbytes = nc.firstinbytes = cls.netchan.bytesin;
		nc.outbytes = nc.firstoutbytes = cls.netchan.bytesout;
	}
	if (nc.active)
	{
		if (!nc.finished && Sys_DoubleTime() - nc.start < NC_SECS)
			return "recording";
		NC_Format();
		nc.active = false;
	}
	return nc.text;
}
