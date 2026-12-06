/* Clamping repeats some sites at the four borders, changing their weights. */
static void
border_rgb(const int *const l[3], int x, int y, int w, int height, const int colour[4], float v[3])
{
	float sum[3] = { 0, 0, 0 };
	int n[3] = { 0, 0, 0 };

	/* each colour: its own value where the site has it, else the mean of its sites in the clamped 3x3 window */
	for (int dy = -1; dy <= 1; dy++) {
		const int *line = l[dy + 1];
		int yy = (int)y + dy;

		yy = yy < 0 ? 0 : yy >= height ? height - 1 : yy;
		for (int dx = -1; dx <= 1; dx++) {
			int xx = x + dx < 0 ? 0 : x + dx >= w ? w - 1 : x + dx;
			int c = colour[(yy & 1) * 2 + (xx & 1)];

			if (dx == 0 && dy == 0) {
				sum[c] = (float)line[xx] * 64;          /* (its own value wins over the neighbours') */
				n[c] = 64;
			} else if (n[c] < 64) {
				sum[c] += (float)line[xx];
				n[c]++;
			}
		}
	}
	for (int c = 0; c < 3; c++) {
		v[c] = n[c] ? sum[c] / n[c] : 0;
	}
}

/* Four adjacent interior sites contain two green samples and two of the
 * same other colour. Their horizontal and vertical neighbours have fixed
 * colours for the whole row. */
static void
interior_four(const struct isp *isp, const struct pipe *p, const int *const l[3],
    int x, bool green_first, bool red_row, const float32x4x3_t *gains, uint8_t *rgb)
{
	const int *top = l[0] + x, *mid = l[1] + x, *bottom = l[2] + x;
	float32x4_t own = vcvtq_f32_s32(vld1q_s32(mid));
	int32x4_t h = vaddq_s32(vld1q_s32(mid - 1), vld1q_s32(mid + 1));
	int32x4_t v = vaddq_s32(vld1q_s32(top), vld1q_s32(bottom));
	int32x4_t diagonals = vaddq_s32(vaddq_s32(vld1q_s32(top - 1), vld1q_s32(top + 1)),
	    vaddq_s32(vld1q_s32(bottom - 1), vld1q_s32(bottom + 1)));
	uint32x4_t green_site = { UINT32_MAX, 0, UINT32_MAX, 0 };
	if (!green_first) {
		green_site = vmvnq_u32(green_site);
	}
	float32x4_t primary = vbslq_f32(green_site, vcvtq_f32_s32(h) * 0.5f, own);
	float32x4_t g = vbslq_f32(green_site, own, vcvtq_f32_s32(vaddq_s32(h, v)) * 0.25f);
	float32x4_t other = vbslq_f32(green_site, vcvtq_f32_s32(v) * 0.5f, vcvtq_f32_s32(diagonals) * 0.25f);
	float32x4_t r = red_row ? primary : other, b = red_row ? other : primary;
	if (gains != NULL) {
		r *= gains->val[0];
		g *= gains->val[1];
		b *= gains->val[2];
	}
	const float32x4_t channels[] = { r, g, b };
	for (unsigned c = 0; c < 3; c++) {
		float32x4_t value = p->identity ? channels[c] * p->m[c][c] :
		    p->m[c][0] * r + p->m[c][1] * g + p->m[c][2] * b;
		int32x4_t at = vcvtq_s32_f32(value + 0.5f);
		at = vmaxq_s32(vdupq_n_s32(0), vminq_s32(at, vdupq_n_s32(4095)));
		for (unsigned lane = 0; lane < 4; lane++) {
			rgb[3 * lane + c] = isp->gamma[at[lane]];
		}
	}
}

/* The interior has two green sites for each red or blue site in the Bayer pattern. */
static void
full_line(const struct isp *isp, const struct annibale_camera_frame *f, const int *const l[3], uint32_t y, const int colour[4],
    const struct pipe *p, uint8_t *rgb)
{
	int w = (int)f->width;
	float v_pos = f->height > 1 ? (float)y / (f->height - 1) : 0, gains[3] = { 1, 1, 1 };
	const int *top = l[0], *mid = l[1], *bottom = l[2];

	for (int x = 0; x < w;) {
		if (x > 0 && w - x > 4 && y > 0 && y + 1 < f->height) {
			const int *row_colours = colour + 2 * (y & 1);
			float32x4x3_t shading;
			if (isp->lsc.on) {
				float gain[4 * 3];
				for (int lane = 0; lane < 4; lane++) {
					lsc_at(isp, (float)(x + lane) / (w - 1), v_pos, gain + 3 * lane);
				}
				shading = vld3q_f32(gain);
			}
			interior_four(isp, p, l, x, row_colours[x & 1] == 1,
			    row_colours[0] == 0 || row_colours[1] == 0,
			    isp->lsc.on ? &shading : NULL, rgb + 3 * x);
			x += 4;
			continue;
		}
		float v[3];
		int site = (int)(y & 1) * 2 + (x & 1);
		int own = colour[site];

		if (x == 0 || x == w - 1 || y == 0 || y == f->height - 1) {
			border_rgb(l, x, (int)y, w, (int)f->height, colour, v);
		} else {
			int horizontal = mid[x - 1] + mid[x + 1];
			int vertical = top[x] + bottom[x];

			v[own] = (float)mid[x];
			if (own == 1) {
				v[colour[site ^ 1]] = horizontal * 0.5f;
				v[colour[site ^ 2]] = vertical * 0.5f;
			} else {
				v[1] = (horizontal + vertical) * 0.25f;
				v[2 - own] = (top[x - 1] + top[x + 1] + bottom[x - 1] + bottom[x + 1]) * 0.25f;
			}
		}
		if (isp->lsc.on) {
			lsc_at(isp, w > 1 ? (float)x / (w - 1) : 0, v_pos, gains);
		}
		pixel(isp, p, v[0] * gains[0], v[1] * gains[1], v[2] * gains[2], rgb + 3 * x);
		x++;
	}
}
