#ifdef SKELETAL
	/*FTESurf Patch 2487: GPU skinning. A blob that lists !!permu SKELETAL gets v_bone, v_weight and m_bones from
	  makevulkanblob, and SKELETAL is the permutation's specialization constant: one module draws posed meshes
	  (SKELETAL true, the bone buffers bound: vk_backend.c VKBE_BindBones) and everything else (SKELETAL false,
	  exactly ftetransform). The weighted sum is GL's (glsl/sys/skeletal.h); rows of a bone are a mat3x4's columns.*/
	mat3x4 skeletalmatrix()
	{
		mat3x4 wmat;
		wmat = m_bones[v_bone.x] * v_weight.x;
		wmat += m_bones[v_bone.y] * v_weight.y;
		wmat += m_bones[v_bone.z] * v_weight.z;
		wmat += m_bones[v_bone.w] * v_weight.w;
		return wmat;
	}
	vec4 skeletalproject(vec3 w)
	{	//as ftetransform
		vec4 proj = (m_modelviewproj*vec4(w,1.0));
		proj.y *= -1;
		proj.z = (proj.z + proj.w) / 2.0;
		return proj;
	}
	vec3 skeletalposition()
	{
		if (!SKELETAL)
			return v_position;
		return vec4(v_position, 1.0) * skeletalmatrix();
	}
	vec4 skeletaltransform()
	{
		if (!SKELETAL)
			return ftetransform();
		return skeletalproject(vec4(v_position, 1.0) * skeletalmatrix());
	}
	vec4 skeletaltransform_wnst(out vec3 w, out vec3 n, out vec3 t, out vec3 b)
	{
		if (!SKELETAL)
		{
			n = v_normal;
			t = v_svector;
			b = v_tvector;
			w = v_position.xyz;
			return ftetransform();
		}
		mat3x4 wmat = skeletalmatrix();
		n = vec4(v_normal.xyz, 0.0) * wmat;
		t = vec4(v_svector.xyz, 0.0) * wmat;
		b = vec4(v_tvector.xyz, 0.0) * wmat;
		w = vec4(v_position.xyz, 1.0) * wmat;
		return skeletalproject(w);
	}
	vec4 skeletaltransform_nst(out vec3 n, out vec3 t, out vec3 b)
	{
		vec3 w;
		return skeletaltransform_wnst(w, n, t, b);
	}
	vec4 skeletaltransform_n(out vec3 n)
	{
		if (!SKELETAL)
		{
			n = v_normal;
			return ftetransform();
		}
		mat3x4 wmat = skeletalmatrix();
		n = vec4(v_normal.xyz, 0.0) * wmat;
		return skeletalproject(vec4(v_position, 1.0) * wmat);
	}
#else
	#define skeletaltransform ftetransform
	vec3 skeletalposition()
	{
		return v_position;
	}
	vec4 skeletaltransform_wnst(out vec3 w, out vec3 n, out vec3 t, out vec3 b)
	{
		n = v_normal;
		t = v_svector;
		b = v_tvector;
		w = v_position.xyz;
		return ftetransform();
	}
	vec4 skeletaltransform_nst(out vec3 n, out vec3 t, out vec3 b)
	{
		n = v_normal;
		t = v_svector;
		b = v_tvector;
		return ftetransform();
	}
	vec4 skeletaltransform_n(out vec3 n)
	{
		n = v_normal;
		return ftetransform();
	}
#endif
