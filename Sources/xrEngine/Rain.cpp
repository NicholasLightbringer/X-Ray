#include "stdafx.h"
#pragma once

#include "Rain.h"
#include "igame_persistent.h"
#include "environment.h"

#ifdef _EDITOR
    #include "ui_toolscustom.h"
#else
    #include "render.h"
	#include "igame_level.h"
	#include "xr_area.h"
	#include "xr_object.h"
	#include "FBasicVisual.h"
	#include "Fmesh.h"
#endif

// Registered by xrGame; this callback avoids adding virtual methods to IGame_Persistent.
ENGINE_API rain_vegetation_material_callback g_rain_vegetation_material_callback = nullptr;

static const int	max_desired_items	= 2500;
static const float	source_radius		= 12.5f;
static const float	source_offset		= 40.f;
static const float	max_distance		= source_offset*1.25f;
static const float	sink_offset			= -(max_distance-source_offset);
static const float	drop_length			= 5.f;
static const float	drop_width			= 0.30f;
static const float	drop_angle			= 3.0f;
static const float	drop_max_angle		= deg2rad(10.f);
static const float	drop_max_wind_vel	= 20.0f;
static const float	drop_speed_min		= 40.f;
static const float	drop_speed_max		= 80.f;

// Rain sound cover detection. Tree visuals and static tree collision materials are ignored.
// Roofs and other solid building geometry remain valid blockers.
static const float	rain_roof_probe_distance	= 3.5f;

// Underground attenuation. The upward probe starts at 8 m, and rain reaches zero by 10 m.
// Adjust rain_depth_fade_end to tune the maximum depth for testing.
static const float	rain_depth_probe_height	= 8.f;
static const float	rain_depth_fade_end		= 10.f;
static const float	rain_depth_probe_range	= 100.f;
static const float	rain_depth_fade_in_time	= 3.0f;
static const float	rain_depth_fade_out_time	= 1.5f;

const int	max_particles		= 1000;
const int	particles_cache		= 400;
const float particles_time		= .3f;
 
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CEffect_Rain::CEffect_Rain()
{
	state							= stIdle;
	under_roof					= FALSE;
	
	snd_Ambient.create				("ambient\\rain",st_Effect,sg_Undefined);
	snd_AmbientInside.create		("ambient\\rain_inside",st_Effect,sg_Undefined);
	inside_mix					= 0.f;
	depth_sound_mix				= 1.f;

	IReader*	F					= FS.r_open("$game_meshes$","dm\\rain.dm"); 
	VERIFY3							(F,"Can't open file.","dm\\rain.dm");
	DM_Drop							= ::Render->model_CreateDM		(F);

	//
	SH_Rain.create					("effects\\rain","fx\\fx_rain");
	hGeom_Rain.create				(FVF::F_LIT, RCache.Vertex.Buffer(), RCache.QuadIB);
	hGeom_Drops.create				(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1, RCache.Vertex.Buffer(), RCache.Index.Buffer());
	p_create						();
	FS.r_close						(F);
}

CEffect_Rain::~CEffect_Rain()
{
	snd_Ambient.destroy				();
	snd_AmbientInside.destroy		();

	// Cleanup
	p_destroy						();
	::Render->model_Delete			(DM_Drop);
}

// Born
void	CEffect_Rain::Born		(Item& dest, float radius)
{
	Fvector		axis;	
    axis.set			(0,-1,0);
	float gust			= g_pGamePersistent->Environment().wind_strength_factor/10.f;
	float k				= g_pGamePersistent->Environment().CurrentEnv.wind_velocity*gust/drop_max_wind_vel;
	clamp				(k,0.f,1.f);
	float	pitch		= drop_max_angle*k-PI_DIV_2;
    axis.setHP			(g_pGamePersistent->Environment().CurrentEnv.wind_direction,pitch);
    
	Fvector&	view	= Device.vCameraPosition;
	float		angle	= ::Random.randF	(0,PI_MUL_2);
	float		dist	= ::Random.randF	(); dist = _sqrt(dist)*radius; 
	float		x		= dist*_cos		(angle);
	float		z		= dist*_sin		(angle);
	dest.D.random_dir	(axis,deg2rad(drop_angle));
	dest.P.set			(x+view.x-dest.D.x*source_offset,source_offset+view.y,z+view.z-dest.D.z*source_offset);
//	dest.P.set			(x+view.x,height+view.y,z+view.z);
	dest.fSpeed			= ::Random.randF	(drop_speed_min,drop_speed_max);

	float height		= max_distance;
	RenewItem			(dest,height,RayPick(dest.P,dest.D,height,collide::rqtBoth));
}

BOOL CEffect_Rain::RayPick(const Fvector& s, const Fvector& d, float& range, collide::rq_target tgt)
{
	BOOL bRes = TRUE;
#ifdef _EDITOR
    Tools->RayPick(s, d, range);
#else
	collide::rq_result RQ;
	CObject* E = g_pGameLevel->CurrentViewEntity();
	bRes = g_pGameLevel->ObjectSpace.RayPick(s, d, range, tgt, RQ, E);
    if (bRes) range = RQ.range;
#endif
    return bRes;
}

// Rain cover queries ignore tree-type visuals, but continue along the same ray
// so a real roof behind a tree canopy can still be detected.
BOOL CEffect_Rain::RayPickCover(const Fvector& s, const Fvector& d, float& range, collide::rq_target tgt)
{
#ifdef _EDITOR
	return RayPick(s, d, range, tgt);
#else
	if (!g_pGameLevel)
		return FALSE;

	Fvector ray_start = s;
	float remaining = range;
	float travelled = 0.f;
	CObject* ignore_object = g_pGameLevel->CurrentViewEntity();

	// There may be several overlapping tree collision proxies along the ray.
	for (u32 hit_index = 0; hit_index < 32 && remaining > EPS_L; ++hit_index)
	{
		collide::rq_result RQ;
		if (!g_pGameLevel->ObjectSpace.RayPick(ray_start, d, remaining, tgt, RQ, ignore_object))
			return FALSE;

		bool vegetation_hit = false;

		// Dynamic tree objects can be identified by their render-visual type.
		if (RQ.O && RQ.O->Visual())
		{
			const u32 visual_type = RQ.O->Visual()->Type;
			vegetation_hit = (visual_type == MT_TREE_ST || visual_type == MT_TREE_PM);
		}
		// Static level CFORM hits have no CObject/visual pointer. Their CDB triangle
		// stores a game-material index, which is resolved inside xrGame through
		// IGame_Persistent (Rain.cpp must not link directly to GMLib).
		else if (RQ.element >= 0 && g_pGamePersistent)
		{
			CDB::TRI* static_tris = g_pGameLevel->ObjectSpace.GetStaticTris();
			if (static_tris)
				if (g_rain_vegetation_material_callback)
					vegetation_hit = g_rain_vegetation_material_callback((u16)static_tris[RQ.element].material);
		}

		if (vegetation_hit)
		{
			const float skip_distance = RQ.range + 0.05f;
			if (skip_distance >= remaining)
				return FALSE;

			ray_start.mad(ray_start, d, skip_distance);
			remaining -= skip_distance;
			travelled += skip_distance;
			continue;
		}

		range = travelled + RQ.range;
		return TRUE;
	}

	return FALSE;
#endif
}

void CEffect_Rain::RenewItem(Item& dest, float height, BOOL bHit)
{
	dest.uv_set			= Random.randI(2);
    if (bHit){
		dest.dwTime_Life= Device.dwTimeGlobal + iFloor(1000.f*height/dest.fSpeed) - Device.dwTimeDelta;
		dest.dwTime_Hit	= Device.dwTimeGlobal + iFloor(1000.f*height/dest.fSpeed) - Device.dwTimeDelta;
		dest.Phit.mad	(dest.P,dest.D,height);
	}else{
		dest.dwTime_Life= Device.dwTimeGlobal + iFloor(1000.f*height/dest.fSpeed) - Device.dwTimeDelta;
		dest.dwTime_Hit	= Device.dwTimeGlobal + iFloor(2*1000.f*height/dest.fSpeed)-Device.dwTimeDelta;
		dest.Phit.set	(dest.P);
	}
}

void	CEffect_Rain::OnFrame	()
{
#ifndef _EDITOR
	if (!g_pGameLevel)			return;
#endif
	// Parse states
	float	factor				= g_pGamePersistent->Environment().CurrentEnv.rain_density;
	float	hemi_factor			= 1.f;
#ifndef _EDITOR
	CObject* E 					= g_pGameLevel->CurrentViewEntity();
	if (E&&E->renderable_ROS())
		hemi_factor				= 1.f-2.0f*(0.3f-_min(_min(1.f,E->renderable_ROS()->get_luminocity_hemi()),0.3f));
#endif

	switch (state)
	{
	case stIdle:		
		if (factor<EPS_L)		return;
		state					= stWorking;
		snd_Ambient.play		(0,sm_Looped);
		snd_AmbientInside.play	(0,sm_Looped);
		snd_Ambient.set_range	(source_offset*2.f,source_offset*4.f);
		snd_AmbientInside.set_range(2.f,25.f);
	break;
	case stWorking:
		if (factor<EPS_L){
			state				= stIdle;
			snd_Ambient.stop	();
			snd_AmbientInside.stop();
			inside_mix = 0.f;
			depth_sound_mix = 1.f;
			return;
		}
		break;
	}

	// Detect a real roof/overhang, ignoring tree visuals and their collision proxies.
#ifndef _EDITOR
	under_roof = FALSE;
	if (g_pGameLevel)
	{
		Fvector ray_start = Device.vCameraPosition;
		ray_start.y += 0.35f;
		Fvector ray_dir;
		ray_dir.set(0.f, 1.f, 0.f);
		float ray_range = rain_roof_probe_distance;
		under_roof = RayPickCover(ray_start, ray_dir, ray_range, collide::rqtBoth);
	}
#endif

	// Keep the original immediate smooth crossfade. Vegetation is filtered by type,
	// so no artificial confirmation delay is necessary.
	float target_inside = under_roof ? 1.f : 0.f;
	float blend_step = Device.fTimeDelta * 1.5f;
	if (inside_mix < target_inside) inside_mix = _min(target_inside, inside_mix + blend_step);
	else if (inside_mix > target_inside) inside_mix = _max(target_inside, inside_mix - blend_step);

	// Fade both rain layers when the camera is deeply below a solid surface.
	// The probe starts above typical low roofs; tree visuals are filtered by type.
	// A solid surface higher than this remains a valid underground-cover hit.
	float target_depth_sound_factor = 1.f;
#ifndef _EDITOR
	if (g_pGameLevel)
	{
		Fvector depth_start = Device.vCameraPosition;
		depth_start.y += rain_depth_probe_height;
		Fvector depth_dir;
		depth_dir.set(0.f, 1.f, 0.f);
		float depth_range = rain_depth_probe_range;
		if (RayPick(depth_start, depth_dir, depth_range, collide::rqtBoth))
		{
			float covered_depth = rain_depth_probe_height + depth_range;
			float fade = (covered_depth - rain_depth_probe_height) / (rain_depth_fade_end - rain_depth_probe_height);
			clamp(fade, 0.f, 1.f);
			// Smoothstep keeps the volume change gradual at both ends.
			fade = fade * fade * (3.f - 2.f * fade);
			target_depth_sound_factor = 1.f - fade;
		}
	}
#endif

	// Smooth the deep-underground fade as well, so entering/leaving a tunnel
	// never produces an abrupt volume step.
	float depth_blend_time = (target_depth_sound_factor < depth_sound_mix) ? rain_depth_fade_in_time : rain_depth_fade_out_time;
	float depth_blend_step = _min(1.f, Device.fTimeDelta / depth_blend_time);
	if (depth_sound_mix > target_depth_sound_factor)
		depth_sound_mix = _max(target_depth_sound_factor, depth_sound_mix - depth_blend_step);
	else if (depth_sound_mix < target_depth_sound_factor)
		depth_sound_mix = _min(target_depth_sound_factor, depth_sound_mix + depth_blend_step);

	float rain_sound_volume = factor * hemi_factor * depth_sound_mix;
	if (snd_Ambient._feedback()){
		Fvector sndP;
		sndP.mad(Device.vCameraPosition,Fvector().set(0,1,0),source_offset);
		snd_Ambient.set_position(sndP);
		snd_Ambient.set_volume(1.1f * rain_sound_volume * (1.f - inside_mix));
	}
	if (snd_AmbientInside._feedback()){
		snd_AmbientInside.set_position(Device.vCameraPosition);
		snd_AmbientInside.set_volume(1.1f * rain_sound_volume * inside_mix);
	}

}

//#include "xr_input.h"
void	CEffect_Rain::Render	()
{
#ifndef _EDITOR
	if (!g_pGameLevel)			return;
#endif
	float	factor				= g_pGamePersistent->Environment().CurrentEnv.rain_density;
	if (factor<EPS_L)			return;

	u32 desired_items			= iFloor	(0.5f*(1.f+factor)*float(max_desired_items));
	// visual
	float		factor_visual	= factor/2.f+.5f;
	Fvector3	f_rain_color	= g_pGamePersistent->Environment().CurrentEnv.rain_color;
	u32			u_rain_color	= color_rgba_f(f_rain_color.x,f_rain_color.y,f_rain_color.z,factor_visual);

	// born _new_ if needed
	float	b_radius_wrap_sqr	= _sqr((source_radius+.5f));
	if (items.size()<desired_items)	{
		// items.reserve		(desired_items);
		while (items.size()<desired_items)	{
			Item				one;
			Born				(one,source_radius);
			items.push_back		(one);
		}
	}

	// build source plane
    Fplane src_plane;
    Fvector norm	={0.f,-1.f,0.f};
    Fvector upper; 	upper.set(Device.vCameraPosition.x,Device.vCameraPosition.y+source_offset,Device.vCameraPosition.z);
    src_plane.build(upper,norm);
	
	// perform update
	u32			vOffset;
	FVF::LIT	*verts		= (FVF::LIT	*) RCache.Vertex.Lock(desired_items*4,hGeom_Rain->vb_stride,vOffset);
	FVF::LIT	*start		= verts;
	const Fvector&	vEye	= Device.vCameraPosition;
	for (u32 I=0; I<items.size(); I++){
		// physics and time control
		Item&	one		=	items[I];

		if (one.dwTime_Hit<Device.dwTimeGlobal)		Hit (one.Phit);
		if (one.dwTime_Life<Device.dwTimeGlobal)	Born(one,source_radius);

// ��������� ������ ??
//.		float xdt		= float(one.dwTime_Hit-Device.dwTimeGlobal)/1000.f;
//.		float dt		= Device.fTimeDelta;//xdt<Device.fTimeDelta?xdt:Device.fTimeDelta;
		float dt		= Device.fTimeDelta;
		one.P.mad		(one.D,one.fSpeed*dt);

		Device.Statistic->TEST1.Begin();
		Fvector	wdir;	wdir.set(one.P.x-vEye.x,0,one.P.z-vEye.z);
		float	wlen	= wdir.square_magnitude();
		if (wlen>b_radius_wrap_sqr)	{
			wlen		= _sqrt(wlen);
//.			Device.Statistic->TEST3.Begin();
			if ((one.P.y-vEye.y)<sink_offset){
				// need born
				one.invalidate();
			}else{
				Fvector		inv_dir, src_p;
				inv_dir.invert(one.D);
				wdir.div	(wlen);
				one.P.mad	(one.P, wdir, -(wlen+source_radius));
				if (src_plane.intersectRayPoint(one.P,inv_dir,src_p)){
					float dist_sqr	= one.P.distance_to_sqr(src_p);
					float height	= max_distance;
					if (RayPick(src_p,one.D,height,collide::rqtBoth)){	
						if (_sqr(height)<=dist_sqr){ 
							one.invalidate	();								// need born
//							Log("1");
						}else{	
							RenewItem	(one,height-_sqrt(dist_sqr),TRUE);		// fly to point
//							Log("2",height-dist);
						}
					}else{
						RenewItem		(one,max_distance-_sqrt(dist_sqr),FALSE);		// fly ...
//						Log("3",1.5f*b_height-dist);
					}
				}else{
					// need born
					one.invalidate();
//					Log("4");
				}
			}
//.			Device.Statistic->TEST3.End();
		}
		Device.Statistic->TEST1.End();

		// Build line
		Fvector&	pos_head	= one.P;
		Fvector		pos_trail;	pos_trail.mad	(pos_head,one.D,-drop_length*factor_visual);
		
		// Culling
		Fvector sC,lineD;	float sR; 
		sC.sub			(pos_head,pos_trail);
		lineD.normalize	(sC);
		sC.mul			(.5f);
		sR				= sC.magnitude();
		sC.add			(pos_trail);
		if (!::Render->ViewBase.testSphere_dirty(sC,sR))	continue;
		
		static Fvector2 UV[2][4]={
			{{0,1},{0,0},{1,1},{1,0}},
			{{1,0},{1,1},{0,0},{0,1}}
		};

		// Everything OK - build vertices
		Fvector	P,lineTop,camDir;
		camDir.sub			(sC,vEye);
		camDir.normalize	();
		lineTop.crossproduct(camDir,lineD);
		float w = drop_width;
		u32 s	= one.uv_set;
		P.mad(pos_trail,lineTop,-w);	verts->set(P,u_rain_color,UV[s][0].x,UV[s][0].y);	verts++;
		P.mad(pos_trail,lineTop,w);		verts->set(P,u_rain_color,UV[s][1].x,UV[s][1].y);	verts++;
		P.mad(pos_head, lineTop,-w);	verts->set(P,u_rain_color,UV[s][2].x,UV[s][2].y);	verts++;
		P.mad(pos_head, lineTop,w);		verts->set(P,u_rain_color,UV[s][3].x,UV[s][3].y);	verts++;
	}
	u32 vCount					= (u32)(verts-start);
	RCache.Vertex.Unlock		(vCount,hGeom_Rain->vb_stride);
	
	// Render if needed
	if (vCount)	{
		HW.pDevice->SetRenderState	(D3DRS_CULLMODE,D3DCULL_NONE);
		RCache.set_xform_world		(Fidentity);
		RCache.set_Shader			(SH_Rain);
		RCache.set_Geometry			(hGeom_Rain);
		RCache.Render				(D3DPT_TRIANGLELIST,vOffset,0,vCount,0,vCount/2);
		HW.pDevice->SetRenderState	(D3DRS_CULLMODE,D3DCULL_CCW);
	}
	
	// Particles
	Particle*	P		= particle_active;
	if (0==P)			return;
	
	{
		float	dt				= Device.fTimeDelta;
		_IndexStream& _IS		= RCache.Index;
		RCache.set_Shader		(DM_Drop->shader);
		
		Fmatrix					mXform,mScale;
		int						pcount  = 0;
		u32						v_offset,i_offset;
		u32						vCount_Lock		= particles_cache*DM_Drop->number_vertices;
		u32						iCount_Lock		= particles_cache*DM_Drop->number_indices;
		IRender_DetailModel::fvfVertexOut* v_ptr= (IRender_DetailModel::fvfVertexOut*) RCache.Vertex.Lock	(vCount_Lock, hGeom_Drops->vb_stride, v_offset);
		u16*					i_ptr			= _IS.Lock													(iCount_Lock, i_offset);
		while (P)	{
			Particle*	next	=	P->next;
			
			// Update
			// P can be zero sometimes and it crashes
			P->time				-=	dt;
			if (P->time<0)	{
				p_free			(P);
				P				=	next;
				continue;
			}

			// Render
			if (::Render->ViewBase.testSphere_dirty(P->bounds.P, P->bounds.R))
			{
				// Build matrix
				float scale			=	P->time / particles_time;
				mScale.scale		(scale,scale,scale);
				mXform.mul_43		(P->mXForm,mScale);
				
				// XForm verts
				DM_Drop->transfer	(mXform,v_ptr,u_rain_color,i_ptr,pcount*DM_Drop->number_vertices);
				v_ptr			+=	DM_Drop->number_vertices;
				i_ptr			+=	DM_Drop->number_indices;
				pcount			++;

				if (pcount >= particles_cache) {
					// flush
					u32	dwNumPrimitives		= iCount_Lock/3;
					RCache.Vertex.Unlock	(vCount_Lock,hGeom_Drops->vb_stride);
					_IS.Unlock				(iCount_Lock);
					RCache.set_Geometry		(hGeom_Drops);
					RCache.Render			(D3DPT_TRIANGLELIST,v_offset, 0,vCount_Lock,i_offset,dwNumPrimitives);
					
					v_ptr					= (IRender_DetailModel::fvfVertexOut*)			RCache.Vertex.Lock	(vCount_Lock, hGeom_Drops->vb_stride, v_offset);
					i_ptr					= _IS.Lock										(iCount_Lock, i_offset);
					
					pcount	= 0;
				}
			}
			
			P = next;
		}

		// Flush if needed
		vCount_Lock						= pcount*DM_Drop->number_vertices;
		iCount_Lock						= pcount*DM_Drop->number_indices;
		u32	dwNumPrimitives				= iCount_Lock/3;
		RCache.Vertex.Unlock			(vCount_Lock,hGeom_Drops->vb_stride);
		_IS.Unlock						(iCount_Lock);
		if (pcount)	{
			RCache.set_Geometry		(hGeom_Drops);
			RCache.Render			(D3DPT_TRIANGLELIST,v_offset,0,vCount_Lock,i_offset,dwNumPrimitives);
		}
	}
}

// startup _new_ particle system
void	CEffect_Rain::Hit		(Fvector& pos)
{
	if (0!=::Random.randI(2))	return;
	Particle*	P	= p_allocate();
	if (0==P)	return;

	P->time						= particles_time;
	P->mXForm.rotateY			(::Random.randF(PI_MUL_2));
	P->mXForm.translate_over	(pos);
	P->mXForm.transform_tiny	(P->bounds.P,DM_Drop->bv_sphere.P);
	P->bounds.R					= DM_Drop->bv_sphere.R;
}

// initialize particles pool
void CEffect_Rain::p_create		()
{
	// pool
	particle_pool.resize	(max_particles);
	for (u32 it=0; it<particle_pool.size(); it++)
	{
		Particle&	P	= particle_pool[it];
		P.prev			= it?(&particle_pool[it-1]):0;
		P.next			= (it<(particle_pool.size()-1))?(&particle_pool[it+1]):0;
	}
	
	// active and idle lists
	particle_active	= 0;
	particle_idle	= &particle_pool.front();
}

// destroy particles pool
void CEffect_Rain::p_destroy	()
{
	// active and idle lists
	particle_active	= 0;
	particle_idle	= 0;
	
	// pool
	particle_pool.clear	();
}

// _delete_ node from _list_
void CEffect_Rain::p_remove	(Particle* P, Particle* &LST)
{
	VERIFY		(P);
	Particle*	prev		= P->prev;	P->prev = NULL;
	Particle*	next		= P->next;	P->next	= NULL;
	if (prev) prev->next	= next;
	if (next) next->prev	= prev;
	if (LST==P)	LST			= next;
}

// insert node at the top of the head
void CEffect_Rain::p_insert	(Particle* P, Particle* &LST)
{
	VERIFY		(P);
	P->prev					= 0;
	P->next					= LST;
	if (LST)	LST->prev	= P;
	LST						= P;
}

// determine size of _list_
int CEffect_Rain::p_size	(Particle* P)
{
	if (0==P)	return 0;
	int cnt = 0;
	while (P)	{
		P	=	P->next;
		cnt +=	1;
	}
	return cnt;
}

// alloc node
CEffect_Rain::Particle*	CEffect_Rain::p_allocate	()
{
	Particle*	P			= particle_idle;
	if (0==P)				return NULL;
	p_remove	(P,particle_idle);
	p_insert	(P,particle_active);
	return		P;
}

// xr_free node
void	CEffect_Rain::p_free(Particle* P)
{
	p_remove	(P,particle_active);
	p_insert	(P,particle_idle);
}
