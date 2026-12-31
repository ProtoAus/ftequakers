#ifdef FRAGMENT_SHADER
// Enabled only for opaque Source colour passes with an active authored mask
// and a multisampled attachment. Single-sample and shadow depth still cut.
layout(constant_id=1) const int source_alpha_to_coverage = 0;

// -1 preserves the ordinary output alpha. Apply nonnegative coverage after
// fog and material alpha so neither changes the sample mask.
float SourceCutoutCoverage(float alpha, float threshold)
{
	if (source_alpha_to_coverage != 0)
	{
		float coverage = (alpha - threshold) / max(fwidth(alpha), 0.0001) + 0.5;
		if (coverage <= 0.0)
			discard;
		return min(coverage, 1.0);
	}
	if (alpha < threshold)
		discard;
	return -1.0;
}
#endif
