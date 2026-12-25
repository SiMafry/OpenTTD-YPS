/* $Id$ */

/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file train_cmd.cpp Handling of trains. */

#include "stdafx.h"
#include "error.h"
#include "articulated_vehicles.h"
#include "command_func.h"
#include "pathfinder/npf/npf_func.h"
#include "pathfinder/yapf/yapf.hpp"
#include "news_func.h"
#include "company_func.h"
#include "newgrf_sound.h"
#include "newgrf_text.h"
#include "strings_func.h"
#include "viewport_func.h"
#include "vehicle_func.h"
#include "sound_func.h"
#include "ai/ai.hpp"
#include "game/game.hpp"
#include "newgrf_station.h"
#include "effectvehicle_func.h"
#include "network/network.h"
#include "spritecache.h"
#include "core/random_func.hpp"
#include "company_base.h"
#include "newgrf.h"
#include "order_backup.h"
#include "zoom_func.h"
#include "newgrf_debug.h"
#include "station_base.h"
#include "economy_base.h"
#include "texteff.hpp"
#include "timetable.h"
#include "pbs.h"
#include "signal_func.h"
#include "group.h"
#include "depot_base.h"
#include "waypoint_base.h"

#include "table/strings.h"
#include "table/train_cmd.h"

#include <vector>

#include "safeguards.h"

Train *ReverseTrainDirection(Train *v, bool run_around = false);

static StationID NextStationInOrders(const Vehicle *v, VehicleOrderID start, StationID skip);
static StationID NextStationInSavedOrders(const Order *first, VehicleOrderID start, StationID skip);
static Train *UnitHead(const Train *x);
static Train *UnitTail(const Train *x);
static bool UnitHas(const Train *x, VehicleID id);

static bool SavedOrdersHaveStation(const Order *first);
static void HandOverToWaitingTrains(StationID station, TileIndex depot, Owner owner);
static void EnterYardDepot(Train *v, StationID station, TileIndex depot);
static bool TryReleaseFromYardDepot(Train *v);
static Vehicle *TrainOnTileEnum(Vehicle *v, void *);

extern void ChangeVehicleViewports(VehicleID from_index, VehicleID to_index);
extern void ChangeVehicleNews(VehicleID from_index, VehicleID to_index);
extern void ChangeVehicleViewWindow(VehicleID from_index, VehicleID to_index);

static Track ChooseTrainTrack(Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool force_res, bool *got_reservation, bool mark_stuck);
static bool TrainCheckIfLineEnds(Train *v, bool reverse = true);
bool TrainController(Train *v, Vehicle *nomove, bool reverse = true); // Also used in vehicle_sl.cpp.
static TileIndex TrainApproachingCrossingTile(const Train *v);
static void CheckIfTrainNeedsService(Train *v);
static void CheckNextTrainTile(Train *v);

static const byte _vehicle_initial_x_fract[4] = {10, 8, 4,  8};
static const byte _vehicle_initial_y_fract[4] = { 8, 4, 8, 10};

template <>
bool IsValidImageIndex<VEH_TRAIN>(uint8 image_index)
{
	return image_index < lengthof(_engine_sprite_base);
}

/**
 * Determine the side in which the train will leave the tile
 *
 * @param direction vehicle direction
 * @param track vehicle track bits
 * @return side of tile the train will leave
 */
static inline DiagDirection TrainExitDir(Direction direction, TrackBits track)
{
	static const TrackBits state_dir_table[DIAGDIR_END] = { TRACK_BIT_RIGHT, TRACK_BIT_LOWER, TRACK_BIT_LEFT, TRACK_BIT_UPPER };

	DiagDirection diagdir = DirToDiagDir(direction);

	/* Determine the diagonal direction in which we will exit this tile */
	if (!HasBit(direction, 0) && track != state_dir_table[diagdir]) {
		diagdir = ChangeDiagDir(diagdir, DIAGDIRDIFF_90LEFT);
	}

	return diagdir;
}


/**
 * Return the cargo weight multiplier to use for a rail vehicle
 * @param cargo Cargo type to get multiplier for
 * @return Cargo weight multiplier
 */
byte FreightWagonMult(CargoID cargo)
{
	if (!CargoSpec::Get(cargo)->is_freight) return 1;
	return _settings_game.vehicle.freight_trains;
}

/** Checks if lengths of all rail vehicles are valid. If not, shows an error message. */
void CheckTrainsLengths()
{
	const Train *v;
	bool first = true;

	FOR_ALL_TRAINS(v) {
		if (v->First() == v && !(v->vehstatus & VS_CRASHED)) {
			for (const Train *u = v, *w = v->Next(); w != NULL; u = w, w = w->Next()) {
				if (u->track != TRACK_BIT_DEPOT) {
					if ((w->track != TRACK_BIT_DEPOT &&
							max(abs(u->x_pos - w->x_pos), abs(u->y_pos - w->y_pos)) != u->CalcNextVehicleOffset()) ||
							(w->track == TRACK_BIT_DEPOT && TicksToLeaveDepot(u) <= 0)) {
						SetDParam(0, v->index);
						SetDParam(1, v->owner);
						ShowErrorMessage(STR_BROKEN_VEHICLE_LENGTH, INVALID_STRING_ID, WL_CRITICAL);

						if (!_networking && first) {
							first = false;
							DoCommandP(0, PM_PAUSED_ERROR, 1, CMD_PAUSE);
						}
						/* Break so we warn only once for each train. */
						break;
					}
				}
			}
		}
	}
}

EngineID ConsistFirstEngine(Train *head, Train *u)
{
	EngineID first_engine = INVALID_ENGINE;
	EngineID last_engine  = INVALID_ENGINE;
	for (Train *t = head; t != NULL && t != u; t = t->Next()) {
		if (t->IsEngine()) first_engine = t->engine_type;
	}
	for (Train *t = head->Last(); t != NULL && t != u; t = t->Previous()) {
		if (t->IsEngine() || t->IsRearDualheaded() ||
			(t->GetLastEnginePart() == t && t->GetFirstEnginePart()->IsEngine())) last_engine = t->engine_type;
	}
	if (HasBit(u->flags, VRF_REVERSE_DIRECTION)) {
		if (u == u->Last()) {
			if (u->IsEngine()) {
				return INVALID_ENGINE;
			}
		}
		if (last_engine != INVALID_ENGINE) {
			return last_engine;
		}
		return first_engine;
	} else {
		if (u == head) {
			if (u->IsEngine()) {
				return INVALID_ENGINE;
			}
		}
		if (first_engine != INVALID_ENGINE) {
			return first_engine;
		}
		return last_engine;
	}
	return INVALID_ENGINE;
}

/**
 * Recalculates the cached stuff of a train. Should be called each time a vehicle is added
 * to/removed from the chain, and when the game is loaded.
 * Note: this needs to be called too for 'wagon chains' (in the depot, without an engine)
 * @param allowed_changes Stuff that is allowed to change.
 * @return if changes are allowed after CCF_CHECK_ONLY mode
 */
bool Train::ConsistChanged(ConsistChangeFlags allowed_changes)
{
	uint16 max_speed = UINT16_MAX;

	assert(this->IsFrontEngine() || this->IsFreeWagon() || this->IsFrontWagon());

	this->gcache.cached_total_length = 0;
	this->compatible_railtypes = RAILTYPES_NONE;

	bool train_can_tilt = true;

	for (Train *u = this; u != NULL; u = u->Next()) {
		const RailVehicleInfo *rvi_u = RailVehInfo(u->engine_type);
		assert(u->First() == this);

		if (allowed_changes & CCF_IMMUTABLE) {
			u->first_engine_type = ConsistFirstEngine(this, u);
		}
		u->gcache.first_engine = u->first_engine_type;

		u->railtype = rvi_u->railtype;

		/* Set user defined data to its default value */
		u->tcache.user_def_data = rvi_u->user_def_data;
		this->InvalidateNewGRFCache();
		u->InvalidateNewGRFCache();
	}

	for (Train *u = this; u != NULL; u = u->Next()) {
		/* Update user defined data (must be done before other properties) */
		u->tcache.user_def_data = GetVehicleProperty(u, PROP_TRAIN_USER_DATA, u->tcache.user_def_data);
		this->InvalidateNewGRFCache();
		u->InvalidateNewGRFCache();
	}

	if (allowed_changes & CCF_IMMUTABLE) {
		for (Train *u = this; u != NULL; u = u->Next()) {
			StoreImmutableVariables(u);
		}
	}

	for (Train *u = this; u != NULL; u = u->Next()) {
		const Engine *e_u = u->GetEngine();
		const RailVehicleInfo *rvi_u = &e_u->u.rail;
		const RailVehicleInfo *rvi_v = u->gcache.first_engine == INVALID_ENGINE ? rvi_u : RailVehInfo(u->gcache.first_engine);

		if (!HasBit(e_u->info.misc_flags, EF_RAIL_TILTS)) train_can_tilt = false;

		/* Cache wagon override sprite group. NULL is returned if there is none */
		u->tcache.cached_override = GetWagonOverrideSpriteSet(u->engine_type, u->cargo_type, u->gcache.first_engine);

		/* Reset colour map */
		u->colourmap = PAL_NONE;

		/* Update powered-wagon-status and visual effect */
		u->UpdateVisualEffect(true);

		if (rvi_v->pow_wag_power != 0 && rvi_u->railveh_type == RAILVEH_WAGON &&
				UsesWagonOverride(u) && !HasBit(u->vcache.cached_vis_effect, VE_DISABLE_WAGON_POWER)) {
			/* wagon is powered */
			SetBit(u->flags, VRF_POWEREDWAGON); // cache 'powered' status
		} else {
			ClrBit(u->flags, VRF_POWEREDWAGON);
		}

		/* Do not count powered wagons for the compatible railtypes, as wagons always
		   have railtype normal */
		if (rvi_u->power > 0) {
			this->compatible_railtypes |= GetRailTypeInfo(u->railtype)->powered_railtypes;
		}

		if (!u->IsArticulatedPart()) {

			/* Some electric engines can be allowed to run on normal rail. It happens to all
			 * existing electric engines when elrails are disabled and then re-enabled */
			if (HasBit(u->flags, VRF_EL_ENGINE_ALLOWED_NORMAL_RAIL)) {
				u->railtype = RAILTYPE_RAIL;
				u->compatible_railtypes |= RAILTYPES_RAIL;
			}

			const Train *t = u->GetMainArticulatedPart();
			/* max speed is the minimum of the speed limits of all vehicles in the consist */
			if ((t->GetEngine()->u.rail.railveh_type != RAILVEH_WAGON || _settings_game.vehicle.wagon_speed_limits) && !UsesWagonOverride(t)) {
				//const Train *t = this->GetMainArticulatedPart();
				uint16 speed = GetVehicleProperty(t, PROP_TRAIN_SPEED, t->GetEngine()->u.rail.max_speed);
				if (speed != 0) max_speed = min(speed, max_speed);
			}
		}

		uint16 new_cap = e_u->DetermineCapacity(u);
		if (allowed_changes & CCF_CAPACITY) {
			if (!(allowed_changes & CCF_CHECK_ONLY)) {
				/* Update vehicle capacity. */
				if (u->cargo_cap > new_cap) u->cargo.Truncate(new_cap);
				u->refit_cap = min(new_cap, u->refit_cap);
				u->cargo_cap = new_cap;
			}
		} else {
			/* Verify capacity hasn't changed. */
			if (allowed_changes & CCF_CHECK_ONLY) {
				if (new_cap != u->cargo_cap) return false;
			} else if (new_cap != u->cargo_cap) ShowNewGrfVehicleError(u->engine_type, STR_NEWGRF_BROKEN, STR_NEWGRF_BROKEN_CAPACITY, GBUG_VEH_CAPACITY, true);
		}
		u->vcache.cached_cargo_age_period = GetVehicleProperty(u, PROP_TRAIN_CARGO_AGE_PERIOD, e_u->info.cargo_age_period);

		/* check the vehicle length (callback) */
		uint16 veh_len = CALLBACK_FAILED;
		if (e_u->GetGRF() != NULL && e_u->GetGRF()->grf_version >= 8) {
			/* Use callback 36 */
			veh_len = GetVehicleProperty(u, PROP_TRAIN_SHORTEN_FACTOR, CALLBACK_FAILED);

			if (veh_len != CALLBACK_FAILED && veh_len >= VEHICLE_LENGTH) {
				ErrorUnknownCallbackResult(e_u->GetGRFID(), CBID_VEHICLE_LENGTH, veh_len);
			}
		} else if (HasBit(e_u->info.callback_mask, CBM_VEHICLE_LENGTH)) {
			/* Use callback 11 */
			veh_len = GetVehicleCallback(CBID_VEHICLE_LENGTH, 0, 0, u->engine_type, u);
		}
		if (veh_len == CALLBACK_FAILED) veh_len = rvi_u->shorten_factor;
		veh_len = VEHICLE_LENGTH - Clamp(veh_len, 0, VEHICLE_LENGTH - 1);

		if (allowed_changes & CCF_LENGTH) {
			if (!(allowed_changes & CCF_CHECK_ONLY)) {
				/* Update vehicle length. */
				u->gcache.cached_veh_length = veh_len;
			}
		} else {
			/* Verify length hasn't changed. */
			if (allowed_changes & CCF_CHECK_ONLY) {
				if (veh_len != u->gcache.cached_veh_length) return false;
			} else if (veh_len != u->gcache.cached_veh_length) VehicleLengthChanged(u);
		}

		this->gcache.cached_total_length += u->gcache.cached_veh_length;
		this->InvalidateNewGRFCache();
		u->InvalidateNewGRFCache();
	}

	/* store consist weight/max speed in cache */
	this->vcache.cached_max_speed = max_speed;
	this->tcache.cached_tilt = train_can_tilt;
	this->tcache.cached_max_curve_speed = this->GetCurveSpeedLimit();

	/* recalculate cached weights and power too (we do this *after* the rest, so it is known which wagons are powered and need extra weight added) */
	this->CargoChanged();

	if (this->IsPrimaryVehicle()) {
		this->UpdateAcceleration();
		SetWindowDirty(WC_VEHICLE_DETAILS, this->index);
		InvalidateWindowData(WC_VEHICLE_REFIT, this->index, VIWD_CONSIST_CHANGED);
		InvalidateWindowData(WC_VEHICLE_ORDERS, this->index, VIWD_CONSIST_CHANGED);
		InvalidateNewGRFInspectWindow(GSF_TRAINS, this->index);
	}
	return true;
}

/**
 * Get the stop location of (the center) of the front vehicle of a train at
 * a platform of a station.
 * @param station_id     the ID of the station where we're stopping
 * @param tile           the tile where the vehicle currently is
 * @param v              the vehicle to get the stop location of
 * @param station_ahead  'return' the amount of 1/16th tiles in front of the train
 * @param station_length 'return' the station length in 1/16th tiles
 * @return the location, calculated from the begin of the station to stop at.
 */
int GetTrainStopLocation(StationID station_id, TileIndex tile, const Train *v, int *station_ahead, int *station_length)
{
	const Station *st = Station::Get(station_id);
	*station_ahead  = st->GetPlatformLength(tile, DirToDiagDir(v->direction)) * TILE_SIZE;
	*station_length = st->GetPlatformLength(tile) * TILE_SIZE;

	/* Default to the middle of the station for stations stops that are not in
	 * the order list like intermediate stations when non-stop is disabled */
	OrderStopLocation osl = OSL_PLATFORM_MIDDLE;
	if (v->gcache.cached_total_length >= *station_length) {
		/* The train is longer than the station, make it stop at the far end of the platform */
		osl = OSL_PLATFORM_FAR_END;
	} else if (v->current_order.IsType(OT_GOTO_STATION) && v->current_order.GetDestination() == station_id) {
		osl = v->current_order.GetStopLocation();
	}

	/* The stop location of the FRONT! of the train */
	int stop;
	switch (osl) {
		default: NOT_REACHED();

		case OSL_PLATFORM_NEAR_END:
			stop = v->gcache.cached_total_length;
			break;

		case OSL_PLATFORM_MIDDLE:
			stop = *station_length - (*station_length - v->gcache.cached_total_length) / 2;
			break;

		case OSL_PLATFORM_FAR_END:
			stop = *station_length;
			break;
	}

	/* Subtract half the front vehicle length of the train so we get the real
	 * stop location of the train. */
	return stop - (v->gcache.cached_veh_length + 1) / 2;
}


/**
 * Computes train speed limit caused by curves
 * @return imposed speed limit
 */
int Train::GetCurveSpeedLimit() const
{
	assert(this->First() == this);

	static const int absolute_max_speed = UINT16_MAX;
	int max_speed = absolute_max_speed;

	if (_settings_game.vehicle.train_acceleration_model == AM_ORIGINAL) return max_speed;

	int curvecount[2] = {0, 0};

	/* first find the curve speed limit */
	int numcurve = 0;
	int sum = 0;
	int pos = 0;
	int lastpos = -1;
	for (const Vehicle *u = this; u->Next() != NULL; u = u->Next(), pos++) {
		Direction this_dir = u->direction;
		Direction next_dir = u->Next()->direction;

		DirDiff dirdiff = DirDifference(this_dir, next_dir);
		if (dirdiff == DIRDIFF_SAME) continue;

		if (dirdiff == DIRDIFF_45LEFT) curvecount[0]++;
		if (dirdiff == DIRDIFF_45RIGHT) curvecount[1]++;
		if (dirdiff == DIRDIFF_45LEFT || dirdiff == DIRDIFF_45RIGHT) {
			if (lastpos != -1) {
				numcurve++;
				sum += pos - lastpos;
				if (pos - lastpos == 1 && max_speed > 88) {
					max_speed = 88;
				}
			}
			lastpos = pos;
		}

		/* if we have a 90 degree turn, fix the speed limit to 60 */
		if (dirdiff == DIRDIFF_90LEFT || dirdiff == DIRDIFF_90RIGHT) {
			max_speed = 61;
		}
	}

	if (numcurve > 0 && max_speed > 88) {
		if (curvecount[0] == 1 && curvecount[1] == 1) {
			max_speed = absolute_max_speed;
		} else {
			sum /= numcurve;
			max_speed = 232 - (13 - Clamp(sum, 1, 12)) * (13 - Clamp(sum, 1, 12));
		}
	}

	if (max_speed != absolute_max_speed) {
		/* Apply the engine's rail type curve speed advantage, if it slowed by curves */
		const RailtypeInfo *rti = GetRailTypeInfo(this->railtype);
		max_speed += (max_speed / 2) * rti->curve_speed;

		if (this->tcache.cached_tilt) {
			/* Apply max_speed bonus of 20% for a tilting train */
			max_speed += max_speed / 5;
		}
	}

	return max_speed;
}

/**
 * Calculates the maximum speed of the vehicle under its current conditions.
 * @return Maximum speed of the vehicle.
 */
int Train::GetCurrentMaxSpeed() const
{
	int max_speed = _settings_game.vehicle.train_acceleration_model == AM_ORIGINAL ?
			this->gcache.cached_max_track_speed :
			this->tcache.cached_max_curve_speed;

	if (_settings_game.vehicle.train_acceleration_model == AM_REALISTIC && IsRailStationTile(this->tile)) {
		StationID sid = GetStationIndex(this->tile);
		if (this->current_order.ShouldStopAtStation(this, sid)) {
			int station_ahead;
			int station_length;
			int stop_at = GetTrainStopLocation(sid, this->tile, this, &station_ahead, &station_length);

			/* The distance to go is whatever is still ahead of the train minus the
			 * distance from the train's stop location to the end of the platform */
			int distance_to_go = station_ahead / TILE_SIZE - (station_length - stop_at) / TILE_SIZE;

			if (distance_to_go > 0) {
				int st_max_speed = 120;

				int delta_v = this->cur_speed / (distance_to_go + 1);
				if (max_speed > (this->cur_speed - delta_v)) {
					st_max_speed = this->cur_speed - (delta_v / 10);
				}

				st_max_speed = max(st_max_speed, 25 * distance_to_go);
				max_speed = min(max_speed, st_max_speed);
			}
		}
	}

	for (const Train *u = this; u != NULL; u = u->Next()) {
		if (_settings_game.vehicle.train_acceleration_model == AM_REALISTIC && u->track == TRACK_BIT_DEPOT) {
			max_speed = min(max_speed, 61);
			break;
		}

		/* Vehicle is on the middle part of a bridge. */
		if (u->track == TRACK_BIT_WORMHOLE && !(u->vehstatus & VS_HIDDEN)) {
			max_speed = min(max_speed, GetBridgeSpec(GetBridgeType(u->tile))->speed);
		}
	}

	max_speed = min(max_speed, this->current_order.GetMaxSpeed());
	if (this->current_order.IsType(OT_GOTO_COUPLE)) max_speed = min(max_speed, 40);
	if (this->IsFrontWagon() && !HasBit(this->flags, VRF_POWEREDWAGON)) max_speed = min(max_speed, 50);
	return min(max_speed, this->gcache.cached_max_track_speed);
}

/** Update acceleration of the train from the cached power and weight. */
void Train::UpdateAcceleration()
{
	assert(this->IsFrontEngine() || this->IsFreeWagon() || this->IsFrontWagon());

	uint power = this->gcache.cached_power;
	uint weight = this->gcache.cached_weight;
	assert(weight != 0);
	this->acceleration = Clamp(power / weight * 4, power > 0, 255);
}

/**
 * Get the width of a train vehicle image in the GUI.
 * @param offset Additional offset for positioning the sprite; set to NULL if not needed
 * @return Width in pixels
 */
int Train::GetDisplayImageWidth(Point *offset) const
{
	int reference_width = TRAININFO_DEFAULT_VEHICLE_WIDTH;
	int vehicle_pitch = 0;

	const Engine *e = this->GetEngine();
	if (e->GetGRF() != NULL && is_custom_sprite(e->u.rail.image_index)) {
		reference_width = e->GetGRF()->traininfo_vehicle_width;
		vehicle_pitch = e->GetGRF()->traininfo_vehicle_pitch;
	}

	if (offset != NULL) {
		offset->x = ScaleGUITrad(reference_width) / 2;
		if (HasBit(this->flags, VRF_REVERSE_DIRECTION)) {
			offset->x -= ScaleGUITrad((VEHICLE_LENGTH - this->gcache.cached_veh_length) * reference_width / VEHICLE_LENGTH);
		}
		offset->y = ScaleGUITrad(vehicle_pitch);
	}
	return ScaleGUITrad(this->gcache.cached_veh_length * reference_width / VEHICLE_LENGTH);
}

static SpriteID GetDefaultTrainSprite(uint8 spritenum, Direction direction)
{
	assert(IsValidImageIndex<VEH_TRAIN>(spritenum));
	return ((direction + _engine_sprite_add[spritenum]) & _engine_sprite_and[spritenum]) + _engine_sprite_base[spritenum];
}

/**
 * Get the sprite to display the train.
 * @param direction Direction of view/travel.
 * @param image_type Visualisation context.
 * @return Sprite to display.
 */
void Train::GetImage(Direction direction, EngineImageType image_type, VehicleSpriteSeq *result) const
{
	uint8 spritenum = this->spritenum;

	if (HasBit(this->flags, VRF_REVERSE_DIRECTION) && !this->IsMultiheaded()) direction = ReverseDir(direction);

	if (is_custom_sprite(spritenum)) {
		GetCustomVehicleSprite(this, (Direction)(direction + 4 * IS_CUSTOM_SECONDHEAD_SPRITE(spritenum)), image_type, result);
		if (result->IsValid()) return;

		spritenum = this->GetEngine()->original_image_index;
	}

	assert(IsValidImageIndex<VEH_TRAIN>(spritenum));
	SpriteID sprite = GetDefaultTrainSprite(spritenum, direction);

	if (this->cargo.StoredCount() >= this->cargo_cap / 2U) sprite += _wagon_full_adder[spritenum];

	result->Set(sprite);
}

static void GetRailIcon(EngineID engine, bool rear_head, int &y, EngineImageType image_type, VehicleSpriteSeq *result)
{
	const Engine *e = Engine::Get(engine);
	Direction dir = rear_head ? DIR_E : DIR_W;
	uint8 spritenum = e->u.rail.image_index;

	if (is_custom_sprite(spritenum)) {
		GetCustomVehicleIcon(engine, dir, image_type, result);
		if (result->IsValid()) {
			if (e->GetGRF() != NULL) {
				y += ScaleGUITrad(e->GetGRF()->traininfo_vehicle_pitch);
			}
			return;
		}

		spritenum = Engine::Get(engine)->original_image_index;
	}

	if (rear_head) spritenum++;

	result->Set(GetDefaultTrainSprite(spritenum, DIR_W));
}

void DrawTrainEngine(int left, int right, int preferred_x, int y, EngineID engine, PaletteID pal, EngineImageType image_type)
{
	if (RailVehInfo(engine)->railveh_type == RAILVEH_MULTIHEAD) {
		int yf = y;
		int yr = y;

		VehicleSpriteSeq seqf, seqr;
		GetRailIcon(engine, false, yf, image_type, &seqf);
		GetRailIcon(engine, true, yr, image_type, &seqr);

		Rect rectf, rectr;
		seqf.GetBounds(&rectf);
		seqr.GetBounds(&rectr);

		preferred_x = Clamp(preferred_x,
				left - UnScaleGUI(rectf.left) + ScaleGUITrad(14),
				right - UnScaleGUI(rectr.right) - ScaleGUITrad(15));

		seqf.Draw(preferred_x - ScaleGUITrad(14), yf, pal, pal == PALETTE_CRASH);
		seqr.Draw(preferred_x + ScaleGUITrad(15), yr, pal, pal == PALETTE_CRASH);
	} else {
		VehicleSpriteSeq seq;
		GetRailIcon(engine, false, y, image_type, &seq);

		Rect rect;
		seq.GetBounds(&rect);
		preferred_x = Clamp(preferred_x,
				left - UnScaleGUI(rect.left),
				right - UnScaleGUI(rect.right));

		seq.Draw(preferred_x, y, pal, pal == PALETTE_CRASH);
	}
}

/**
 * Get the size of the sprite of a train sprite heading west, or both heads (used for lists).
 * @param engine The engine to get the sprite from.
 * @param[out] width The width of the sprite.
 * @param[out] height The height of the sprite.
 * @param[out] xoffs Number of pixels to shift the sprite to the right.
 * @param[out] yoffs Number of pixels to shift the sprite downwards.
 * @param image_type Context the sprite is used in.
 */
void GetTrainSpriteSize(EngineID engine, uint &width, uint &height, int &xoffs, int &yoffs, EngineImageType image_type)
{
	int y = 0;

	VehicleSpriteSeq seq;
	GetRailIcon(engine, false, y, image_type, &seq);

	Rect rect;
	seq.GetBounds(&rect);

	width  = UnScaleGUI(rect.right - rect.left + 1);
	height = UnScaleGUI(rect.bottom - rect.top + 1);
	xoffs  = UnScaleGUI(rect.left);
	yoffs  = UnScaleGUI(rect.top);

	if (RailVehInfo(engine)->railveh_type == RAILVEH_MULTIHEAD) {
		GetRailIcon(engine, true, y, image_type, &seq);
		seq.GetBounds(&rect);

		/* Calculate values relative to an imaginary center between the two sprites. */
		width = ScaleGUITrad(TRAININFO_DEFAULT_VEHICLE_WIDTH) + UnScaleGUI(rect.right) - xoffs;
		height = max<uint>(height, UnScaleGUI(rect.bottom - rect.top + 1));
		xoffs  = xoffs - ScaleGUITrad(TRAININFO_DEFAULT_VEHICLE_WIDTH) / 2;
		yoffs  = min(yoffs, UnScaleGUI(rect.top));
	}
}

/**
 * Build a railroad wagon.
 * @param tile     tile of the depot where rail-vehicle is built.
 * @param flags    type of operation.
 * @param e        the engine to build.
 * @param ret[out] the vehicle that has been built.
 * @return the cost of this operation or an error.
 */
static CommandCost CmdBuildRailWagon(TileIndex tile, DoCommandFlag flags, const Engine *e, Vehicle **ret)
{
	const RailVehicleInfo *rvi = &e->u.rail;

	/* Check that the wagon can drive on the track in question */
	if (!IsCompatibleRail(rvi->railtype, GetRailType(tile))) return CMD_ERROR;

	if (flags & DC_EXEC) {
		Train *v = new Train();
		*ret = v;
		v->spritenum = rvi->image_index;

		v->engine_type = e->index;
		v->gcache.first_engine = INVALID_ENGINE; // needs to be set before first callback

		DiagDirection dir = GetRailDepotDirection(tile);

		v->direction = DiagDirToDir(dir);
		v->tile = tile;

		int x = TileX(tile) * TILE_SIZE | _vehicle_initial_x_fract[dir];
		int y = TileY(tile) * TILE_SIZE | _vehicle_initial_y_fract[dir];

		v->x_pos = x;
		v->y_pos = y;
		v->z_pos = GetSlopePixelZ(x, y);
		v->owner = _current_company;
		v->track = TRACK_BIT_DEPOT;
		v->vehstatus = VS_HIDDEN | VS_DEFPAL;

		v->SetWagon();

		v->SetFreeWagon();
		InvalidateWindowData(WC_VEHICLE_DEPOT, v->tile);

		v->cargo_type = e->GetDefaultCargoType();
		v->cargo_cap = rvi->capacity;
		v->refit_cap = 0;

		v->railtype = rvi->railtype;

		v->date_of_last_service = _date;
		v->build_year = _cur_year;
		v->sprite_seq.Set(SPR_IMG_QUERY);
		v->random_bits = VehicleRandomBits();

		v->group_id = DEFAULT_GROUP;

		AddArticulatedParts(v);

		_new_vehicle_id = v->index;

		v->UpdatePosition();
		v->First()->ConsistChanged(CCF_ARRANGE);
		UpdateTrainGroupID(v->First());

		CheckConsistencyOfArticulatedVehicle(v);

		/* Try to connect the vehicle to one of free chains of wagons. */
		Train *w;
		FOR_ALL_TRAINS(w) {
			if (w->tile == tile &&              ///< Same depot
					w->IsFreeWagon() &&             ///< A free wagon chain
					w->engine_type == e->index &&   ///< Same type
					w->First() != v &&              ///< Don't connect to ourself
					!(w->vehstatus & VS_CRASHED)) { ///< Not crashed/flooded
				DoCommand(0, v->index | 1 << 20, w->Last()->index, DC_EXEC, CMD_MOVE_RAIL_VEHICLE);
				break;
			}
		}
	}

	return CommandCost();
}

/** Move all free vehicles in the depot to the train */
static void NormalizeTrainVehInDepot(const Train *u)
{
	const Train *v;
	FOR_ALL_TRAINS(v) {
		if (v->IsFreeWagon() && v->tile == u->tile &&
				v->track == TRACK_BIT_DEPOT) {
			if (DoCommand(0, v->index | 1 << 20, u->index, DC_EXEC,
					CMD_MOVE_RAIL_VEHICLE).Failed())
				break;
		}
	}
}

static void AddRearEngineToMultiheadedTrain(Train *v)
{
	Train *u = new Train();
	v->value >>= 1;
	u->value = v->value;
	u->direction = v->direction;
	u->owner = v->owner;
	u->tile = v->tile;
	u->x_pos = v->x_pos;
	u->y_pos = v->y_pos;
	u->z_pos = v->z_pos;
	u->track = TRACK_BIT_DEPOT;
	u->vehstatus = v->vehstatus & ~VS_STOPPED;
	u->spritenum = v->spritenum + 1;
	u->cargo_type = v->cargo_type;
	u->cargo_subtype = v->cargo_subtype;
	u->cargo_cap = v->cargo_cap;
	u->refit_cap = v->refit_cap;
	u->railtype = v->railtype;
	u->engine_type = v->engine_type;
	u->date_of_last_service = v->date_of_last_service;
	u->build_year = v->build_year;
	u->sprite_seq.Set(SPR_IMG_QUERY);
	u->random_bits = VehicleRandomBits();
	v->SetMultiheaded();
	u->SetMultiheaded();
	v->SetNext(u);
	u->UpdatePosition();

	/* Now we need to link the front and rear engines together */
	v->other_multiheaded_part = u;
	u->other_multiheaded_part = v;
}

/**
 * Build a railroad vehicle.
 * @param tile     tile of the depot where rail-vehicle is built.
 * @param flags    type of operation.
 * @param e        the engine to build.
 * @param data     bit 0 prevents any free cars from being added to the train.
 * @param ret[out] the vehicle that has been built.
 * @return the cost of this operation or an error.
 */
CommandCost CmdBuildRailVehicle(TileIndex tile, DoCommandFlag flags, const Engine *e, uint16 data, Vehicle **ret)
{
	const RailVehicleInfo *rvi = &e->u.rail;

	if (rvi->railveh_type == RAILVEH_WAGON) return CmdBuildRailWagon(tile, flags, e, ret);

	/* Check if depot and new engine uses the same kind of tracks *
	 * We need to see if the engine got power on the tile to avoid electric engines in non-electric depots */
	if (!HasPowerOnRail(rvi->railtype, GetRailType(tile))) return CMD_ERROR;

	if (flags & DC_EXEC) {
		DiagDirection dir = GetRailDepotDirection(tile);
		int x = TileX(tile) * TILE_SIZE + _vehicle_initial_x_fract[dir];
		int y = TileY(tile) * TILE_SIZE + _vehicle_initial_y_fract[dir];

		Train *v = new Train();
		*ret = v;
		v->direction = DiagDirToDir(dir);
		v->tile = tile;
		v->owner = _current_company;
		v->x_pos = x;
		v->y_pos = y;
		v->z_pos = GetSlopePixelZ(x, y);
		v->track = TRACK_BIT_DEPOT;
		v->vehstatus = VS_HIDDEN | VS_STOPPED | VS_DEFPAL;
		v->spritenum = rvi->image_index;
		v->cargo_type = e->GetDefaultCargoType();
		v->cargo_cap = rvi->capacity;
		v->refit_cap = 0;
		v->last_station_visited = INVALID_STATION;
		v->last_loading_station = INVALID_STATION;

		v->engine_type = e->index;
		v->gcache.first_engine = INVALID_ENGINE; // needs to be set before first callback

		v->reliability = e->reliability;
		v->reliability_spd_dec = e->reliability_spd_dec;
		v->max_age = e->GetLifeLengthInDays();

		v->railtype = rvi->railtype;
		_new_vehicle_id = v->index;

		v->SetServiceInterval(Company::Get(_current_company)->settings.vehicle.servint_trains);
		v->date_of_last_service = _date;
		v->build_year = _cur_year;
		v->sprite_seq.Set(SPR_IMG_QUERY);
		v->random_bits = VehicleRandomBits();

		if (e->flags & ENGINE_EXCLUSIVE_PREVIEW) SetBit(v->vehicle_flags, VF_BUILT_AS_PROTOTYPE);
		v->SetServiceIntervalIsPercent(Company::Get(_current_company)->settings.vehicle.servint_ispercent);

		v->group_id = DEFAULT_GROUP;

		v->SetFrontEngine();
		v->SetEngine();

		v->UpdatePosition();

		if (rvi->railveh_type == RAILVEH_MULTIHEAD) {
			AddRearEngineToMultiheadedTrain(v);
		} else {
			AddArticulatedParts(v);
		}

		v->ConsistChanged(CCF_ARRANGE);
		UpdateTrainGroupID(v);

		if (!HasBit(data, 0) && !(flags & DC_AUTOREPLACE)) { // check if the cars should be added to the new vehicle
			NormalizeTrainVehInDepot(v);
		}

		CheckConsistencyOfArticulatedVehicle(v);
	}

	return CommandCost();
}

static Train *FindGoodVehiclePos(const Train *src)
{
	EngineID eng = src->engine_type;
	TileIndex tile = src->tile;

	Train *dst;
	FOR_ALL_TRAINS(dst) {
		if (dst->IsFreeWagon() && dst->tile == tile && !(dst->vehstatus & VS_CRASHED)) {
			/* check so all vehicles in the line have the same engine. */
			Train *t = dst;
			while (t->engine_type == eng) {
				t = t->Next();
				if (t == NULL) return dst;
			}
		}
	}

	return NULL;
}

/** Helper type for lists/vectors of trains */
typedef SmallVector<Train *, 16> TrainList;

/**
 * Make a backup of a train into a train list.
 * @param list to make the backup in
 * @param t    the train to make the backup of
 */
static void MakeTrainBackup(TrainList &list, Train *t)
{
	for (; t != NULL; t = t->Next()) *list.Append() = t;
}

/**
 * Restore the train from the backup list.
 * @param list the train to restore.
 */
static void RestoreTrainBackup(TrainList &list)
{
	/* No train, nothing to do. */
	if (list.Length() == 0) return;

	Train *prev = NULL;
	/* Iterate over the list and rebuild it. */
	for (Train **iter = list.Begin(); iter != list.End(); iter++) {
		Train *t = *iter;
		if (prev != NULL) {
			prev->SetNext(t);
		} else if (t->Previous() != NULL) {
			/* Make sure the head of the train is always the first in the chain. */
			t->Previous()->SetNext(NULL);
		}
		prev = t;
	}
}

/**
 * Remove the given wagon from its consist.
 * @param part the part of the train to remove.
 * @param chain whether to remove the whole chain.
 */
static void RemoveFromConsist(Train *part, bool chain = false)
{
	Train *tail = chain ? part->Last() : part->GetLastEnginePart();

	/* Unlink at the front, but make it point to the next
	 * vehicle after the to be remove part. */
	if (part->Previous() != NULL) part->Previous()->SetNext(tail->Next());

	/* Unlink at the back */
	tail->SetNext(NULL);
}

/**
 * Inserts a chain into the train at dst.
 * @param dst   the place where to append after.
 * @param chain the chain to actually add.
 */
static void InsertInConsist(Train *dst, Train *chain)
{
	/* We do not want to add something in the middle of an articulated part. */
	assert(dst->Next() == NULL || !dst->Next()->IsArticulatedPart());

	chain->Last()->SetNext(dst->Next());
	dst->SetNext(chain);
}

/**
 * Normalise the dual heads in the train, i.e. if one is
 * missing move that one to this train.
 * @param t the train to normalise.
 */
static void NormaliseDualHeads(Train *t)
{
	for (; t != NULL; t = t->GetNextVehicle()) {
		if (!t->IsMultiheaded() || !t->IsEngine()) continue;

		/* Make sure that there are no free cars before next engine */
		Train *u;
		for (u = t; u->Next() != NULL && !u->Next()->IsEngine(); u = u->Next()) {}

		if (u == t->other_multiheaded_part) continue;

		/* Remove the part from the 'wrong' train */
		RemoveFromConsist(t->other_multiheaded_part);
		/* And add it to the 'right' train */
		InsertInConsist(u, t->other_multiheaded_part);
	}
}

/**
 * Normalise the sub types of the parts in this chain.
 * @param chain the chain to normalise.
 */
static void NormaliseSubtypes(Train *chain)
{
	/* Nothing to do */
	if (chain == NULL) return;

	/* We must be the first in the chain. */
	assert(chain->Previous() == NULL);

	/* Set the appropriate bits for the first in the chain. */
	if (chain->IsWagon()) {
		if (!chain->IsFrontWagon()) chain->SetFreeWagon();
	} else {
		assert(chain->IsEngine());
		chain->SetFrontEngine();
	}

	/* Now clear the bits for the rest of the chain */
	for (Train *t = chain->Next(); t != NULL; t = t->Next()) {
		t->ClearFreeWagon();
		t->ClearFrontEngine();
		t->ClearFrontWagon();
	}
}

/**
 * Check/validate whether we may actually build a new train.
 * @note All vehicles are/were 'heads' of their chains.
 * @param original_dst The original destination chain.
 * @param dst          The destination chain after constructing the train.
 * @param original_dst The original source chain.
 * @param dst          The source chain after constructing the train.
 * @return possible error of this command.
 */
static CommandCost CheckNewTrain(Train *original_dst, Train *dst, Train *original_src, Train *src)
{
	/* Just add 'new' engines and subtract the original ones.
	 * If that's less than or equal to 0 we can be sure we did
	 * not add any engines (read: trains) along the way. */
	if ((src          != NULL && src->unitnumber          ? 1 : 0) +
			(dst          != NULL && dst->unitnumber          ? 1 : 0) -
			(original_src != NULL && original_src->unitnumber ? 1 : 0) -
			(original_dst != NULL && original_dst->unitnumber ? 1 : 0) <= 0) {
		return CommandCost();
	}

	/* Get a free unit number and check whether it's within the bounds.
	 * There will always be a maximum of one new train. */
	if (GetFreeUnitNumber(VEH_TRAIN, src != NULL ? src->owner : dst->owner) <= _settings_game.vehicle.max_trains) return CommandCost();

	return_cmd_error(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
}

/**
 * Check whether the train parts can be attached.
 * @param t the train to check
 * @return possible error of this command.
 */
static CommandCost CheckTrainAttachment(Train *t)
{
	/* No multi-part train, no need to check. */
	if (t == NULL || t->Next() == NULL || (!t->IsEngine() && t->IsStoppedInDepot())) return CommandCost();

	/* The maximum length for a train. For each part we decrease this by one
	 * and if the result is negative the train is simply too long. */
	int allowed_len = _settings_game.vehicle.max_train_length * TILE_SIZE - t->gcache.cached_veh_length;

	Train *head = t;
	Train *prev = t;

	/* Break the prev -> t link so it always holds within the loop. */
	t = t->Next();
	prev->SetNext(NULL);

	/* Make sure the cache is cleared. */
	head->InvalidateNewGRFCache();

	while (t != NULL) {
		allowed_len -= t->gcache.cached_veh_length;

		Train *next = t->Next();

		bool main_part = false;
		if (!HasBit(t->flags, VRF_REVERSE_DIRECTION)) {
			if (!t->IsArticulatedPart()) main_part = true;
		} else {
			if (!t->HasArticulatedPart()) main_part = true;
		}

		/* Unlink the to-be-added piece; it is already unlinked from the previous
		 * part due to the fact that the prev -> t link is broken. */
		t->SetNext(NULL);

		/* Don't check callback for articulated or rear dual headed parts */
		if (main_part && !t->IsRearDualheaded()) {
			/* Back up and clear the first_engine data to avoid using wagon override group */
			EngineID first_engine = t->gcache.first_engine;
			t->gcache.first_engine = INVALID_ENGINE;

			/* We don't want the cache to interfere. head's cache is cleared before
			 * the loop and after each callback does not need to be cleared here. */
			t->InvalidateNewGRFCache();

			uint16 callback = GetVehicleCallbackParent(CBID_TRAIN_ALLOW_WAGON_ATTACH, 0, 0, head->engine_type, t, head);

			/* Restore original first_engine data */
			t->gcache.first_engine = first_engine;

			/* We do not want to remember any cached variables from the test run */
			t->InvalidateNewGRFCache();
			head->InvalidateNewGRFCache();

			if (callback != CALLBACK_FAILED) {
				/* A failing callback means everything is okay */
				StringID error = STR_NULL;

				if (head->GetGRF()->grf_version < 8) {
					if (callback == 0xFD) error = STR_ERROR_INCOMPATIBLE_RAIL_TYPES;
					if (callback  < 0xFD) error = GetGRFStringID(head->GetGRFID(), 0xD000 + callback);
					if (callback >= 0x100) ErrorUnknownCallbackResult(head->GetGRFID(), CBID_TRAIN_ALLOW_WAGON_ATTACH, callback);
				} else {
					if (callback < 0x400) {
						error = GetGRFStringID(head->GetGRFID(), 0xD000 + callback);
					} else {
						switch (callback) {
							case 0x400: // allow if railtypes match (always the case for OpenTTD)
							case 0x401: // allow
								break;

							default:    // unknown reason -> disallow
							case 0x402: // disallow attaching
								error = STR_ERROR_INCOMPATIBLE_RAIL_TYPES;
								break;
						}
					}
				}

				if (error != STR_NULL) return_cmd_error(error);
			}
		}

		/* And link it to the new part. */
		prev->SetNext(t);
		prev = t;
		t = next;
	}

	if (allowed_len < 0) return_cmd_error(STR_ERROR_TRAIN_TOO_LONG);
	return CommandCost();
}

/**
 * Validate whether we are going to create valid trains.
 * @note All vehicles are/were 'heads' of their chains.
 * @param original_dst The original destination chain.
 * @param dst          The destination chain after constructing the train.
 * @param original_dst The original source chain.
 * @param dst          The source chain after constructing the train.
 * @param check_limit  Whether to check the vehicle limit.
 * @return possible error of this command.
 */
static CommandCost ValidateTrains(Train *original_dst, Train *dst, Train *original_src, Train *src, bool check_limit)
{
	/* Check whether we may actually construct the trains. */
	CommandCost ret = CheckTrainAttachment(src);
	if (ret.Failed()) return ret;
	ret = CheckTrainAttachment(dst);
	if (ret.Failed()) return ret;

	/* Check whether we need to build a new train. */
	return check_limit ? CheckNewTrain(original_dst, dst, original_src, src) : CommandCost();
}

/**
 * Arrange the trains in the wanted way.
 * @param dst_head   The destination chain of the to be moved vehicle.
 * @param dst        The destination for the to be moved vehicle.
 * @param src_head   The source chain of the to be moved vehicle.
 * @param src        The to be moved vehicle.
 * @param move_chain Whether to move all vehicles after src or not.
 */
static void ArrangeTrains(Train **dst_head, Train *dst, Train **src_head, Train *src, bool move_chain)
{
	/* First determine the front of the two resulting trains */
	if (*src_head == *dst_head) {
		/* If we aren't moving part(s) to a new train, we are just moving the
		 * front back and there is not destination head. */
		*dst_head = NULL;
	} else if (*dst_head == NULL) {
		/* If we are moving to a new train the head of the move train would become
		 * the head of the new vehicle. */
		*dst_head = src;
	}

	if (src == *src_head) {
		/* If we are moving the front of a train then we are, in effect, creating
		 * a new head for the train. Point to that. Unless we are moving the whole
		 * train in which case there is not 'source' train anymore.
		 * In case we are a multiheaded part we want the complete thing to come
		 * with us, so src->GetNextUnit(), however... when we are e.g. a wagon
		 * that is followed by a rear multihead we do not want to include that. */
		*src_head = move_chain ? NULL :
				(src->IsMultiheaded() ? src->GetNextUnit() : src->GetNextVehicle());
	}

	/* Now it's just simply removing the part that we are going to move from the
	 * source train and *if* the destination is a not a new train add the chain
	 * at the destination location. */
	RemoveFromConsist(src, move_chain);
	if (*dst_head != src) InsertInConsist(dst, src);

	/* Now normalise the dual heads, that is move the dual heads around in such
	 * a way that the head and rear of a dual head are in the same train */
	NormaliseDualHeads(*src_head);
	NormaliseDualHeads(*dst_head);
}

/**
 * Normalise the head of the train again, i.e. that is tell the world that
 * we have changed and update all kinds of variables.
 * @param head the train to update.
 */
static void NormaliseTrainHead(Train *head, ConsistChangeFlags allowed_changes)
{
	/* Not much to do! */
	if (head == NULL) return;

	/* Tell the 'world' the train changed. */
	head->ConsistChanged(allowed_changes);
	UpdateTrainGroupID(head);

	/* Not a front engine, i.e. a free wagon chain. No need to do more. */
	if (!head->IsPrimaryVehicle()) return;

	/* Update the refit button and window */
	InvalidateWindowData(WC_VEHICLE_REFIT, head->index, VIWD_CONSIST_CHANGED);
	SetWindowWidgetDirty(WC_VEHICLE_VIEW, head->index, WID_VV_REFIT);

	/* If we don't have a unit number yet, set one. */
	if (head->unitnumber != 0) return;
	head->unitnumber = GetFreeUnitNumber(VEH_TRAIN, head->owner);
}

/**
 * Move a rail vehicle around inside the depot.
 * @param tile unused
 * @param flags type of operation
 *              Note: DC_AUTOREPLACE is set when autoreplace tries to undo its modifications or moves vehicles to temporary locations inside the depot.
 * @param p1 various bitstuffed elements
 * - p1 (bit  0 - 19) source vehicle index
 * - p1 (bit      20) move all vehicles following the source vehicle
 * @param p2 what wagon to put the source wagon AFTER, XXX - INVALID_VEHICLE to make a new line
 * @param text unused
 * @return the cost of this operation or an error
 */
CommandCost CmdMoveRailVehicle(TileIndex tile, DoCommandFlag flags, uint32 p1, uint32 p2, const char *text)
{
	VehicleID s = GB(p1, 0, 20);
	VehicleID d = GB(p2, 0, 20);
	bool move_chain = HasBit(p1, 20);

	Train *src = Train::GetIfValid(s);
	if (src == NULL) return CMD_ERROR;

	CommandCost ret = CheckOwnership(src->owner);
	if (ret.Failed()) return ret;

	/* Do not allow moving crashed vehicles inside the depot, it is likely to cause asserts later */
	if (src->vehstatus & VS_CRASHED) return CMD_ERROR;

	/* if nothing is selected as destination, try and find a matching vehicle to drag to. */
	Train *dst;
	if (d == INVALID_VEHICLE) {
		dst = src->IsEngine() ? NULL : FindGoodVehiclePos(src);
	} else {
		dst = Train::GetIfValid(d);
		if (dst == NULL) return CMD_ERROR;

		CommandCost ret = CheckOwnership(dst->owner);
		if (ret.Failed()) return ret;

		/* Do not allow appending to crashed vehicles, too */
		if (dst->vehstatus & VS_CRASHED) return CMD_ERROR;
	}

	/* if an articulated part is being handled, deal with its parent vehicle */
	src = src->GetFirstEnginePart();
	if (dst != NULL) {
		dst = dst->GetFirstEnginePart();
	}

	/* don't move the same vehicle.. */
	if (src == dst) return CommandCost();

	/* locate the head of the two chains */
	Train *src_head = src->First();
	Train *dst_head;
	if (dst != NULL) {
		dst_head = dst->First();
		if (dst_head->tile != src_head->tile) return CMD_ERROR;
		/* Now deal with articulated part of destination wagon */
		dst = dst->GetLastEnginePart();
	} else {
		dst_head = NULL;
	}

	if (src->IsRearDualheaded()) return_cmd_error(STR_ERROR_REAR_ENGINE_FOLLOW_FRONT);

	/* When moving all wagons, we can't have the same src_head and dst_head */
	if (move_chain && src_head == dst_head) return CommandCost();

	/* When moving a multiheaded part to be place after itself, bail out. */
	if (!move_chain && dst != NULL && dst->IsRearDualheaded() && src == dst->other_multiheaded_part) return CommandCost();

	/* Check if all vehicles in the source train are stopped inside a depot. */
	if (!src_head->IsStoppedInDepot()) return_cmd_error(STR_ERROR_TRAINS_CAN_ONLY_BE_ALTERED_INSIDE_A_DEPOT);

	/* Check if all vehicles in the destination train are stopped inside a depot. */
	if (dst_head != NULL && !dst_head->IsStoppedInDepot()) return_cmd_error(STR_ERROR_TRAINS_CAN_ONLY_BE_ALTERED_INSIDE_A_DEPOT);

	/* First make a backup of the order of the trains. That way we can do
	 * whatever we want with the order and later on easily revert. */
	TrainList original_src;
	TrainList original_dst;

	MakeTrainBackup(original_src, src_head);
	MakeTrainBackup(original_dst, dst_head);

	/* Also make backup of the original heads as ArrangeTrains can change them.
	 * For the destination head we do not care if it is the same as the source
	 * head because in that case it's just a copy. */
	Train *original_src_head = src_head;
	Train *original_dst_head = (dst_head == src_head ? NULL : dst_head);

	/* We want this information from before the rearrangement, but execute this after the validation.
	 * original_src_head can't be NULL; src is by definition != NULL, so src_head can't be NULL as
	 * src->GetFirst() always yields non-NULL, so eventually original_src_head != NULL as well. */
	bool original_src_head_front_engine = original_src_head->IsPrimaryVehicle();
	bool original_dst_head_front_engine = original_dst_head != NULL && original_dst_head->IsPrimaryVehicle();

	/* (Re)arrange the trains in the wanted arrangement. */
	ArrangeTrains(&dst_head, dst, &src_head, src, move_chain);

	if ((flags & DC_AUTOREPLACE) == 0) {
		/* If the autoreplace flag is set we do not need to test for the validity
		 * because we are going to revert the train to its original state. As we
		 * assume the original state was correct autoreplace can skip this. */
		CommandCost ret = ValidateTrains(original_dst_head, dst_head, original_src_head, src_head, true);
		if (ret.Failed()) {
			/* Restore the train we had. */
			RestoreTrainBackup(original_src);
			RestoreTrainBackup(original_dst);
			return ret;
		}
	}

	/* do it? */
	if (flags & DC_EXEC) {
		/* Remove old heads from the statistics */
		if (original_src_head_front_engine) GroupStatistics::CountVehicle(original_src_head, -1);
		if (original_dst_head_front_engine) GroupStatistics::CountVehicle(original_dst_head, -1);

		/* First normalise the sub types of the chains. */
		NormaliseSubtypes(src_head);
		NormaliseSubtypes(dst_head);

		/* There are 14 different cases:
		 *  1) front engine gets moved to a new train, it stays a front engine.
		 *     a) the 'next' part is a wagon that becomes a free wagon chain.
		 *     b) the 'next' part is an engine that becomes a front engine.
		 *     c) there is no 'next' part, nothing else happens
		 *  2) front engine gets moved to another train, it is not a front engine anymore
		 *     a) the 'next' part is a wagon that becomes a free wagon chain.
		 *     b) the 'next' part is an engine that becomes a front engine.
		 *     c) there is no 'next' part, nothing else happens
		 *  3) front engine gets moved to later in the current train, it is not a front engine anymore.
		 *     a) the 'next' part is a wagon that becomes a free wagon chain.
		 *     b) the 'next' part is an engine that becomes a front engine.
		 *  4) free wagon gets moved
		 *     a) the 'next' part is a wagon that becomes a free wagon chain.
		 *     b) the 'next' part is an engine that becomes a front engine.
		 *     c) there is no 'next' part, nothing else happens
		 *  5) non front engine gets moved and becomes a new train, nothing else happens
		 *  6) non front engine gets moved within a train / to another train, nothing hapens
		 *  7) wagon gets moved, nothing happens
		 */
		if (src == original_src_head && original_src_head_front_engine && !src->IsPrimaryVehicle()) {
			/* Cases #2 and #3: the front engine gets trashed. */
			DeleteWindowById(WC_VEHICLE_VIEW, src->index);
			DeleteWindowById(WC_VEHICLE_ORDERS, src->index);
			DeleteWindowById(WC_VEHICLE_REFIT, src->index);
			DeleteWindowById(WC_VEHICLE_DETAILS, src->index);
			DeleteWindowById(WC_VEHICLE_TIMETABLE, src->index);
			DeleteNewGRFInspectWindow(GSF_TRAINS, src->index);
			SetWindowDirty(WC_COMPANY, _current_company);

			/* Delete orders, group stuff and the unit number as we're not the
			 * front of any vehicle anymore. */
			DeleteVehicleOrders(src);
			RemoveVehicleFromGroup(src);
			src->unitnumber = 0;
		}

		/* We weren't a front engine but are becoming one. So
		 * we should be put in the default group. */
		if (original_src_head != src && dst_head == src) {
			SetTrainGroupID(src, DEFAULT_GROUP);
			SetWindowDirty(WC_COMPANY, _current_company);
		}

		/* Add new heads to statistics */
		if (src_head != NULL && src_head->IsPrimaryVehicle()) GroupStatistics::CountVehicle(src_head, 1);
		if (dst_head != NULL && dst_head->IsPrimaryVehicle()) GroupStatistics::CountVehicle(dst_head, 1);

		/* Handle 'new engine' part of cases #1b, #2b, #3b, #4b and #5 in NormaliseTrainHead. */
		NormaliseTrainHead(src_head, CCF_ARRANGE);
		NormaliseTrainHead(dst_head, CCF_ARRANGE);

		if ((flags & DC_NO_CARGO_CAP_CHECK) == 0) {
			CheckCargoCapacity(src_head);
			CheckCargoCapacity(dst_head);
		}

		if (src_head != NULL) src_head->First()->MarkDirty();
		if (dst_head != NULL) dst_head->First()->MarkDirty();

		/* We are undoubtedly changing something in the depot and train list. */
		InvalidateWindowData(WC_VEHICLE_DEPOT, src->tile);
		InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
	} else {
		/* We don't want to execute what we're just tried. */
		RestoreTrainBackup(original_src);
		RestoreTrainBackup(original_dst);
	}

	return CommandCost();
}

/**
 * Sell a (single) train wagon/engine.
 * @param flags type of operation
 * @param t     the train wagon to sell
 * @param data  the selling mode
 * - data = 0: only sell the single dragged wagon/engine (and any belonging rear-engines)
 * - data = 1: sell the vehicle and all vehicles following it in the chain
 *             if the wagon is dragged, don't delete the possibly belonging rear-engine to some front
 * @param user  the user for the order backup.
 * @return the cost of this operation or an error
 */
CommandCost CmdSellRailWagon(DoCommandFlag flags, Vehicle *t, uint16 data, uint32 user)
{
	/* Sell a chain of vehicles or not? */
	bool sell_chain = HasBit(data, 0);

	Train *v = Train::From(t)->GetFirstEnginePart();
	Train *first = v->First();

	if (v->IsRearDualheaded()) return_cmd_error(STR_ERROR_REAR_ENGINE_FOLLOW_FRONT);

	/* First make a backup of the order of the train. That way we can do
	 * whatever we want with the order and later on easily revert. */
	TrainList original;
	MakeTrainBackup(original, first);

	/* We need to keep track of the new head and the head of what we're going to sell. */
	Train *new_head = first;
	Train *sell_head = NULL;

	/* Split the train in the wanted way. */
	ArrangeTrains(&sell_head, NULL, &new_head, v, sell_chain);

	/* We don't need to validate the second train; it's going to be sold. */
	CommandCost ret = ValidateTrains(NULL, NULL, first, new_head, (flags & DC_AUTOREPLACE) == 0);
	if (ret.Failed()) {
		/* Restore the train we had. */
		RestoreTrainBackup(original);
		return ret;
	}

	if (first->orders.list == NULL && !OrderList::CanAllocateItem()) {
		/* Restore the train we had. */
		RestoreTrainBackup(original);
		return_cmd_error(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);
	}

	CommandCost cost(EXPENSES_NEW_VEHICLES);
	for (Train *t = sell_head; t != NULL; t = t->Next()) cost.AddCost(-t->value);

	/* do it? */
	if (flags & DC_EXEC) {
		/* First normalise the sub types of the chain. */
		NormaliseSubtypes(new_head);

		if (v == first && v->IsEngine() && !sell_chain && new_head != NULL && new_head->IsFrontEngine()) {
			/* We are selling the front engine. In this case we want to
			 * 'give' the order, unit number and such to the new head. */
			new_head->orders.list = first->orders.list;
			new_head->AddToShared(first);
			DeleteVehicleOrders(first);

			/* Copy other important data from the front engine */
			new_head->CopyVehicleConfigAndStatistics(first);
			GroupStatistics::CountVehicle(new_head, 1); // after copying over the profit
		} else if (v->IsPrimaryVehicle() && data & (MAKE_ORDER_BACKUP_FLAG >> 20)) {
			OrderBackup::Backup(v, user);
		}

		/* We need to update the information about the train. */
		NormaliseTrainHead(new_head, CCF_ARRANGE);

		/* We are undoubtedly changing something in the depot and train list. */
		InvalidateWindowData(WC_VEHICLE_DEPOT, v->tile);
		InvalidateWindowClassesData(WC_TRAINS_LIST, 0);

		/* Actually delete the sold 'goods' */
		delete sell_head;
	} else {
		/* We don't want to execute what we're just tried. */
		RestoreTrainBackup(original);
	}

	return cost;
}

void Train::UpdateDeltaXY(Direction direction)
{
	if (HasBit(this->flags, VRF_REVERSE_DIRECTION)) direction = ReverseDir(direction);

	/* Set common defaults. */
	this->x_offs    = -1;
	this->y_offs    = -1;
	this->x_extent  =  3;
	this->y_extent  =  3;
	this->z_extent  =  6;
	this->x_bb_offs =  0;
	this->y_bb_offs =  0;

	if (!IsDiagonalDirection(direction)) {
		static const int _sign_table[] =
		{
			/* x, y */
			-1, -1, // DIR_N
			-1,  1, // DIR_E
			 1,  1, // DIR_S
			 1, -1, // DIR_W
		};

		int half_shorten = (VEHICLE_LENGTH - this->gcache.cached_veh_length) / 2;

		/* For all straight directions, move the bound box to the centre of the vehicle, but keep the size. */
		this->x_offs -= half_shorten * _sign_table[direction];
		this->y_offs -= half_shorten * _sign_table[direction + 1];
		this->x_extent += this->x_bb_offs = half_shorten * _sign_table[direction];
		this->y_extent += this->y_bb_offs = half_shorten * _sign_table[direction + 1];
	} else {
		switch (direction) {
				/* Shorten southern corner of the bounding box according the vehicle length
				 * and center the bounding box on the vehicle. */
			case DIR_NE:
				this->x_offs    = 1 - (this->gcache.cached_veh_length + 1) / 2;
				this->x_extent  = this->gcache.cached_veh_length - 1;
				this->x_bb_offs = -1;
				break;

			case DIR_NW:
				this->y_offs    = 1 - (this->gcache.cached_veh_length + 1) / 2;
				this->y_extent  = this->gcache.cached_veh_length - 1;
				this->y_bb_offs = -1;
				break;

				/* Move northern corner of the bounding box down according to vehicle length
				 * and center the bounding box on the vehicle. */
			case DIR_SW:
				this->x_offs    = 1 + (this->gcache.cached_veh_length + 1) / 2 - VEHICLE_LENGTH;
				this->x_extent  = VEHICLE_LENGTH - 1;
				this->x_bb_offs = VEHICLE_LENGTH - this->gcache.cached_veh_length - 1;
				break;

			case DIR_SE:
				this->y_offs    = 1 + (this->gcache.cached_veh_length + 1) / 2 - VEHICLE_LENGTH;
				this->y_extent  = VEHICLE_LENGTH - 1;
				this->y_bb_offs = VEHICLE_LENGTH - this->gcache.cached_veh_length - 1;
				break;

			default:
				NOT_REACHED();
		}
	}
}

/**
 * Mark a train as stuck and stop it if it isn't stopped right now.
 * @param v %Train to mark as being stuck.
 */
static void MarkTrainAsStuck(Train *v)
{
	if (!HasBit(v->flags, VRF_TRAIN_STUCK)) {
		/* It is the first time the problem occurred, set the "train stuck" flag. */
		SetBit(v->flags, VRF_TRAIN_STUCK);

		v->wait_counter = 0;

		/* Stop train */
		v->cur_speed = 0;
		v->subspeed = 0;
		v->SetLastSpeed();

		SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
	}
}

/**
 * Swap the two up/down flags in two ways:
 * - Swap values of \a swap_flag1 and \a swap_flag2, and
 * - If going up previously (#GVF_GOINGUP_BIT set), the #GVF_GOINGDOWN_BIT is set, and vice versa.
 * @param swap_flag1 [inout] First train flag.
 * @param swap_flag2 [inout] Second train flag.
 */
static void SwapTrainFlags(uint16 *swap_flag1, uint16 *swap_flag2)
{
	uint16 flag1 = *swap_flag1;
	uint16 flag2 = *swap_flag2;

	/* Clear the flags */
	ClrBit(*swap_flag1, GVF_GOINGUP_BIT);
	ClrBit(*swap_flag1, GVF_GOINGDOWN_BIT);
	ClrBit(*swap_flag2, GVF_GOINGUP_BIT);
	ClrBit(*swap_flag2, GVF_GOINGDOWN_BIT);

	/* Reverse the rail-flags (if needed) */
	if (HasBit(flag1, GVF_GOINGUP_BIT)) {
		SetBit(*swap_flag2, GVF_GOINGDOWN_BIT);
	} else if (HasBit(flag1, GVF_GOINGDOWN_BIT)) {
		SetBit(*swap_flag2, GVF_GOINGUP_BIT);
	}
	if (HasBit(flag2, GVF_GOINGUP_BIT)) {
		SetBit(*swap_flag1, GVF_GOINGDOWN_BIT);
	} else if (HasBit(flag2, GVF_GOINGDOWN_BIT)) {
		SetBit(*swap_flag1, GVF_GOINGUP_BIT);
	}
}

/**
 * Updates some variables after swapping the vehicle.
 * @param v swapped vehicle
 */
static void UpdateStatusAfterSwap(Train *v)
{
	/* Call the proper EnterTile function unless we are in a wormhole. */
	if (v->track != TRACK_BIT_WORMHOLE) {
		VehicleEnterTile(v, v->tile, v->x_pos, v->y_pos);
	} else {
		/* VehicleEnter_TunnelBridge() sets TRACK_BIT_WORMHOLE when the vehicle
		 * is on the last bit of the bridge head (frame == TILE_SIZE - 1).
		 * If we were swapped with such a vehicle, we have set TRACK_BIT_WORMHOLE,
		 * when we shouldn't have. Check if this is the case. */
		TileIndex vt = TileVirtXY(v->x_pos, v->y_pos);
		if (IsTileType(vt, MP_TUNNELBRIDGE)) {
			VehicleEnterTile(v, vt, v->x_pos, v->y_pos);
			if (v->track != TRACK_BIT_WORMHOLE && IsBridgeTile(v->tile)) {
				/* We have just left the wormhole, possibly set the
				 * "goingdown" bit. UpdateInclination() can be used
				 * because we are at the border of the tile. */
				v->UpdatePosition();
				v->UpdateInclination(true, true);
				return;
			}
		}
	}

	v->UpdatePosition();
	v->UpdateViewport(true, true);
}

/**
 * Swap vehicles \a l and \a r in consist \a v, and reverse their direction.
 * @param v Consist to change.
 * @param l %Vehicle index in the consist of the first vehicle.
 * @param r %Vehicle index in the consist of the second vehicle.
 */
void ReverseTrainSwapVeh(Train *v, int l, int r)
{
	Train *a, *b;

	/* locate vehicles to swap */
	for (a = v; l != 0; l--) a = a->Next();
	for (b = v; r != 0; r--) b = b->Next();

	if (a != b) {
		/* swap the hidden bits */
		{
			uint16 tmp = (a->vehstatus & ~VS_HIDDEN) | (b->vehstatus & VS_HIDDEN);
			b->vehstatus = (b->vehstatus & ~VS_HIDDEN) | (a->vehstatus & VS_HIDDEN);
			a->vehstatus = tmp;
		}

		Swap(a->track, b->track);
		Swap(a->direction, b->direction);
		Swap(a->x_pos, b->x_pos);
		Swap(a->y_pos, b->y_pos);
		Swap(a->tile,  b->tile);
		Swap(a->z_pos, b->z_pos);

		SwapTrainFlags(&a->gv_flags, &b->gv_flags);

		UpdateStatusAfterSwap(a);
		UpdateStatusAfterSwap(b);
	} else {
		/* Swap GVF_GOINGUP_BIT/GVF_GOINGDOWN_BIT.
		 * This is a little bit redundant way, a->gv_flags will
		 * be (re)set twice, but it reduces code duplication */
		SwapTrainFlags(&a->gv_flags, &a->gv_flags);
		UpdateStatusAfterSwap(a);
	}
}

/**
 * Swap vehicles \a l and \a r in consist \a v and turn them around, the way
 * original OpenTTD reverses a train (used for the 'run around' reversal).
 * Unlike #ReverseTrainSwapVeh this also reverses the direction of the vehicles,
 * which the decouple patch moved out of #UpdateStatusAfterSwap.
 * @param v Consist to change.
 * @param l %Vehicle index in the consist of the first vehicle.
 * @param r %Vehicle index in the consist of the second vehicle.
 */
static void ReverseTrainSwapVehRunAround(Train *v, int l, int r)
{
	Train *a, *b;

	/* locate vehicles to swap */
	for (a = v; l != 0; l--) a = a->Next();
	for (b = v; r != 0; r--) b = b->Next();

	if (a != b) {
		/* swap the hidden bits */
		{
			uint16 tmp = (a->vehstatus & ~VS_HIDDEN) | (b->vehstatus & VS_HIDDEN);
			b->vehstatus = (b->vehstatus & ~VS_HIDDEN) | (a->vehstatus & VS_HIDDEN);
			a->vehstatus = tmp;
		}

		Swap(a->track, b->track);
		Swap(a->direction, b->direction);
		Swap(a->x_pos, b->x_pos);
		Swap(a->y_pos, b->y_pos);
		Swap(a->tile,  b->tile);
		Swap(a->z_pos, b->z_pos);

		SwapTrainFlags(&a->gv_flags, &b->gv_flags);

		if (a->track != TRACK_BIT_DEPOT) a->direction = ReverseDir(a->direction);
		if (b->track != TRACK_BIT_DEPOT) b->direction = ReverseDir(b->direction);
		UpdateStatusAfterSwap(a);
		UpdateStatusAfterSwap(b);
	} else {
		SwapTrainFlags(&a->gv_flags, &a->gv_flags);
		if (a->track != TRACK_BIT_DEPOT) a->direction = ReverseDir(a->direction);
		UpdateStatusAfterSwap(a);
	}
}

void ReverseTrainMultiheaded(Train *v)
{
	for (Train *t = v; t != NULL; t = t->Next()) {
		if (t->IsMultiheaded()) {
			if (t->IsEngine()) {
				t->ClearEngine();
				Swap(t->spritenum, t->other_multiheaded_part->spritenum);
			} else {
				t->SetEngine();
			}
		}
	}
}

void ReverseTrainArticulated(Train *v)
{
	for (Train *t = v; t != NULL; t = t->GetNextVehicle()) {
		if (t->HasArticulatedPart()) {
			Train *a = t->GetLastEnginePart();
			a->ClearArticulatedPart();
			t->SetArticulatedPart();
			if (t->IsEngine()) {
				t->ClearEngine();
				if (!t->IsPrimaryVehicle()) t->vehstatus &= ~VS_STOPPED;
				a->SetEngine();
				a->vehstatus |= VS_STOPPED;
			}
			if (t->IsWagon()) {
				t->ClearWagon();
				a->SetWagon();
			}
			Swap(t->value, a->value);
			Swap(t->max_age, a->max_age);
			t = a;
		}
	}
}

static Train *ReverseTrainChain(Train *v)
{
	assert(v == v->First());

	Train *new_first = v->Last();
	Train *tmp = v;
	Train *tmp2 = NULL;
	for (Train *a = v->Next(); a != NULL; a = a->Next()) {
		tmp->SetNext(tmp2);
		tmp2 = tmp;
		tmp = a;
	}
	tmp->SetNext(tmp2);

	return new_first;
}

void ReverseTrainOrientation(Train *v)
{
	for (Train *t = v; t != NULL; t = t->Next()) {
		/* Reverse the direction. */
		if (t->track != TRACK_BIT_DEPOT) t->direction = ReverseDir(t->direction);

		ToggleBit(t->flags, VRF_REVERSE_DIRECTION);
	}
}

/**
 * Move the station-loading state from the old front vehicle to the new one.
 * Reversing a train in this patch makes the last vehicle the new front, so
 * everything that belongs to "the train that is loading" has to move along:
 * the station's list of loading vehicles, the cargo payment, the filling
 * percentage text and the load/unload timer. Without this the old front
 * (now an ordinary wagon) stays registered as loading at the station, its
 * percentage text stays on the platform, and the next load at that station
 * asserts in LoadUnloadVehicle().
 * @param old_front Vehicle that was the front before the reversal.
 * @param new_front Vehicle that is the front now.
 */
static void TransferLoadingState(Train *old_front, Train *new_front)
{
	if (old_front == new_front) return;

	/* The filling percentage text is drawn at the front's position;
	 * move it right away to the new front, the other end of the train. */
	HideFillingPercent(&new_front->fill_percent_te_id);
	if (old_front->fill_percent_te_id != INVALID_TE_ID) {
		HideFillingPercent(&old_front->fill_percent_te_id);
		StringID percent_up_down = STR_NULL;
		int percent = CalcPercentVehicleFilled(new_front, &percent_up_down);
		new_front->fill_percent_te_id = ShowFillingPercent(new_front->x_pos, new_front->y_pos, new_front->z_pos + 20, percent, percent_up_down);
	}

	new_front->load_unload_ticks = old_front->load_unload_ticks;
	new_front->last_loading_station = old_front->last_loading_station;

	/* Loading progress flags belong to the front only. The new front is a
	 * former wagon whose copies of these bits are stale; a stale "loading
	 * finished" would make the train leave and skip to its next order. */
	static const VehicleFlags front_only_flags[] = { VF_LOADING_FINISHED, VF_STOP_LOADING, VF_PATHFINDER_LOST };
	for (uint i = 0; i < lengthof(front_only_flags); i++) {
		SB(new_front->vehicle_flags, front_only_flags[i], 1, HasBit(old_front->vehicle_flags, front_only_flags[i]) ? 1 : 0);
		ClrBit(old_front->vehicle_flags, front_only_flags[i]);
	}

	if (old_front->cargo_payment != NULL) {
		assert(new_front->cargo_payment == NULL);
		new_front->cargo_payment = old_front->cargo_payment;
		new_front->cargo_payment->front = new_front;
		old_front->cargo_payment = NULL;
	}

	/* Replace the old front in every station loading list it is in. */
	Station *st;
	FOR_ALL_STATIONS(st) {
		for (std::list<Vehicle *>::iterator it = st->loading_vehicles.begin(); it != st->loading_vehicles.end(); ++it) {
			if (*it == old_front) *it = new_front;
		}
	}

	/* The old front is just a wagon now; it must not look like it is loading. */
	if (old_front->current_order.IsType(OT_LOADING)) old_front->current_order.Free();
}

static Train *ReverseTrainVeh(Train *v)
{
	ReverseTrainArticulated(v);
	ReverseTrainMultiheaded(v);

	Train *new_front = ReverseTrainChain(v);
	if (new_front->IsEngine()) {
		new_front->SetFrontEngine();
	} else {
		new_front->SetFrontWagon();
	}

	ReverseTrainOrientation(new_front);

	if (v == new_front) return v;
	if (v->orders.list != NULL || OrderList::CanAllocateItem()) {
		DeleteVehicleOrders(new_front, false, new_front->GetNumOrders() != v->GetNumOrders());

		new_front->orders.list = v->orders.list;
		new_front->AddToShared(v);
	}

	if (v->IsFrontEngine()) {
		v->ClearFrontEngine();
	}
	if (v->IsFrontWagon()) {
		v->ClearFrontWagon();
	}

	if (v->vehstatus & VS_STOPPED) {
		new_front->vehstatus |= VS_STOPPED;
		if (v->IsWagon()) v->vehstatus &= ~VS_STOPPED;
	} else {
		new_front->vehstatus &= ~VS_STOPPED;
		if (v->IsEngine()) v->vehstatus |= VS_STOPPED;
	}

	new_front->CopyVehicleConfigAndStatistics(v);
	/* The old front is a plain vehicle now; it must not keep the unit number,
	 * or it would show up again as a duplicate number when it becomes a front
	 * again (e.g. after decoupling). */
	v->unitnumber = 0;
	TransferLoadingState(v, new_front);
	ChangeVehicleViewports(v->index, new_front->index);
	ChangeVehicleViewWindow(v->index, new_front->index);
	ChangeVehicleNews(v->index, new_front->index);
	DeleteVehicleOrders(v);

	return new_front;
}

/**
 * Check if the vehicle is a train
 * @param v vehicle on tile
 * @return v if it is a train, NULL otherwise
 */
static Vehicle *TrainOnTileEnum(Vehicle *v, void *)
{
	return (v->type == VEH_TRAIN) ? v : NULL;
}


/**
 * Checks if a train is approaching a rail-road crossing
 * @param v vehicle on tile
 * @param data tile with crossing we are testing
 * @return v if it is approaching a crossing, NULL otherwise
 */
static Vehicle *TrainApproachingCrossingEnum(Vehicle *v, void *data)
{
	if (v->type != VEH_TRAIN || (v->vehstatus & VS_CRASHED)) return NULL;

	Train *t = Train::From(v);
	if (!t->IsPrimaryVehicle()) return NULL;

	TileIndex tile = *(TileIndex *)data;

	if (TrainApproachingCrossingTile(t) != tile) return NULL;

	return t;
}


/**
 * Finds a vehicle approaching rail-road crossing
 * @param tile tile to test
 * @return true if a vehicle is approaching the crossing
 * @pre tile is a rail-road crossing
 */
static bool TrainApproachingCrossing(TileIndex tile)
{
	assert(IsLevelCrossingTile(tile));

	DiagDirection dir = AxisToDiagDir(GetCrossingRailAxis(tile));
	TileIndex tile_from = tile + TileOffsByDiagDir(dir);

	if (HasVehicleOnPos(tile_from, &tile, &TrainApproachingCrossingEnum)) return true;

	dir = ReverseDiagDir(dir);
	tile_from = tile + TileOffsByDiagDir(dir);

	return HasVehicleOnPos(tile_from, &tile, &TrainApproachingCrossingEnum);
}


/**
 * Sets correct crossing state
 * @param tile tile to update
 * @param sound should we play sound?
 * @pre tile is a rail-road crossing
 */
void UpdateLevelCrossing(TileIndex tile, bool sound)
{
	assert(IsLevelCrossingTile(tile));

	/* reserved || train on crossing || train approaching crossing */
	bool new_state = HasCrossingReservation(tile) || HasVehicleOnPos(tile, NULL, &TrainOnTileEnum) || TrainApproachingCrossing(tile);

	if (new_state != IsCrossingBarred(tile)) {
		if (new_state && sound) {
			if (_settings_client.sound.ambient) SndPlayTileFx(SND_0E_LEVEL_CROSSING, tile);
		}
		SetCrossingBarred(tile, new_state);
		MarkTileDirtyByTile(tile);
	}
}


/**
 * Bars crossing and plays ding-ding sound if not barred already
 * @param tile tile with crossing
 * @pre tile is a rail-road crossing
 */
static inline void MaybeBarCrossingWithSound(TileIndex tile)
{
	if (!IsCrossingBarred(tile)) {
		BarCrossing(tile);
		if (_settings_client.sound.ambient) SndPlayTileFx(SND_0E_LEVEL_CROSSING, tile);
		MarkTileDirtyByTile(tile);
	}
}


static void AdvanceWagonsAfterCouple(Train *v)
{
	int difference = v->CalcNextVehicleOffset();
	int diff_x = abs(v->x_pos - v->Next()->x_pos);
	int diff_y = abs(v->y_pos - v->Next()->y_pos);
	int real_diff = max(diff_x, diff_y);
	real_diff = real_diff - difference;

	assert(real_diff >= 0);
	
	for (int i = 0; i < real_diff; i++) TrainController(v->Next(), NULL);
}


/**
 * Turn a train around.
 * @param v %Train to turn around.
 */
/**
 * Advances wagons for a run-around reversal, needed for variable length wagons.
 * This one is called before the train is reversed. (From original OpenTTD.)
 * @param v First vehicle in chain
 */
static void AdvanceWagonsBeforeSwap(Train *v)
{
	Train *base = v;
	Train *first = base; // first vehicle to move
	Train *last = v->Last(); // last vehicle to move
	uint length = CountVehiclesInChain(v);

	while (length > 2) {
		last = last->Previous();
		first = first->Next();

		int differential = base->CalcNextVehicleOffset() - last->CalcNextVehicleOffset();

		/* do not update images now
		 * negative differential will be handled in AdvanceWagonsAfterSwap() */
		for (int i = 0; i < differential; i++) TrainController(first, last->Next());

		base = first; // == base->Next()
		length -= 2;
	}
}

/**
 * Advances wagons for a run-around reversal, needed for variable length wagons.
 * This one is called after the train is reversed. (From original OpenTTD.)
 * @param v First vehicle in chain
 */
static void AdvanceWagonsAfterSwap(Train *v)
{
	/* first of all, fix the situation when the train was entering a depot */
	Train *dep = v; // last vehicle in front of just left depot
	while (dep->Next() != NULL && (dep->track == TRACK_BIT_DEPOT || dep->Next()->track != TRACK_BIT_DEPOT)) {
		dep = dep->Next(); // find first vehicle outside of a depot, with next vehicle inside a depot
	}

	Train *leave = dep->Next(); // first vehicle in a depot we are leaving now

	if (leave != NULL) {
		/* 'pull' next wagon out of the depot, so we won't miss it (it could stay in depot forever) */
		int d = TicksToLeaveDepot(dep);

		if (d <= 0) {
			leave->vehstatus &= ~VS_HIDDEN; // move it out of the depot
			leave->track = TrackToTrackBits(GetRailDepotTrack(leave->tile));
			for (int i = 0; i >= d; i--) TrainController(leave, NULL); // maybe move it, and maybe let another wagon leave
		}
	} else {
		dep = NULL; // no vehicle in a depot, so no vehicle leaving a depot
	}

	Train *base = v;
	Train *first = base; // first vehicle to move
	Train *last = v->Last(); // last vehicle to move
	uint length = CountVehiclesInChain(v);

	/* We have to make sure all wagons that leave a depot because of train reversing are moved correctly
	 * they have already correct spacing, so we have to make sure they are moved how they should */
	bool nomove = (dep == NULL); // If there is no vehicle leaving a depot, limit the number of wagons moved immediately.

	while (length > 2) {
		/* we reached vehicle (originally) in front of a depot, stop now
		 * (we would move wagons that are already moved with new wagon length). */
		if (base == dep) break;

		/* the last wagon was that one leaving a depot, so do not move it anymore */
		if (last == dep) nomove = true;

		last = last->Previous();
		first = first->Next();

		int differential = last->CalcNextVehicleOffset() - base->CalcNextVehicleOffset();

		/* do not update images now */
		for (int i = 0; i < differential; i++) TrainController(first, (nomove ? last->Next() : NULL));

		base = first; // == base->Next()
		length -= 2;
	}
}

/**
 * Turn a train around.
 * @param v %Train to turn around.
 * @param run_around If true, reverse the way original OpenTTD does: the order of
 *                   the vehicles stays the same, so the locomotive "runs around"
 *                   to the other end of the train. If false, reverse the way the
 *                   decouple patch does: the whole chain is flipped and the
 *                   locomotive stays where it is (the train is pushed).
 * @return The front of the train after reversing (it changes when the chain is flipped).
 */
Train *ReverseTrainDirection(Train *v, bool run_around)
{
	if (IsRailDepotTile(v->tile)) {
		InvalidateWindowData(WC_VEHICLE_DEPOT, v->tile);
	}

	/* Clear path reservation in front if train is not stuck. */
	if (!HasBit(v->flags, VRF_TRAIN_STUCK)) FreeTrainTrackReservation(v);

	/* Check if we were approaching a rail/road-crossing */
	TileIndex crossing = TrainApproachingCrossingTile(v);

	if (run_around) {
		/* count number of vehicles */
		int r = CountVehiclesInChain(v) - 1;  // number of vehicles - 1

		AdvanceWagonsBeforeSwap(v);

		/* swap start<>end, start+1<>end-1, ... */
		int l = 0;
		do {
			ReverseTrainSwapVehRunAround(v, l++, r--);
		} while (l <= r);

		AdvanceWagonsAfterSwap(v);

		/* The filling percentage is drawn above the front, which just moved. */
		if (v->fill_percent_te_id != INVALID_TE_ID) {
			HideFillingPercent(&v->fill_percent_te_id);
			StringID percent_up_down = STR_NULL;
			int percent = CalcPercentVehicleFilled(v, &percent_up_down);
			v->fill_percent_te_id = ShowFillingPercent(v->x_pos, v->y_pos, v->z_pos + 20, percent, percent_up_down);
		}
	} else {
		v = ReverseTrainVeh(v);
	}

	if (IsRailDepotTile(v->tile)) {
		InvalidateWindowData(WC_VEHICLE_DEPOT, v->tile);
	}

	ToggleBit(v->flags, VRF_TOGGLE_REVERSE);

	ClrBit(v->flags, VRF_REVERSING);

	/* recalculate cached data */
	v->ConsistChanged(CCF_TRACK);

	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);

	/* The run-around swap already did this for every vehicle. */
	if (!run_around) {
		for (Train *u = v; u != NULL; u = u->Next()) {
			SwapTrainFlags(&u->gv_flags, &u->gv_flags);
			UpdateStatusAfterSwap(u);
		}
	}

	/* update all images */
	for (Train *u = v; u != NULL; u = u->Next()) u->UpdateViewport(false, false);

	/* update crossing we were approaching */
	if (crossing != INVALID_TILE) UpdateLevelCrossing(crossing);

	/* maybe we are approaching crossing now, after reversal */
	crossing = TrainApproachingCrossingTile(v);
	if (crossing != INVALID_TILE) MaybeBarCrossingWithSound(crossing);

	/* If we are inside a depot after reversing, don't bother with path reserving. */
	if (v->track == TRACK_BIT_DEPOT) {
		/* Can't be stuck here as inside a depot is always a safe tile. */
		if (HasBit(v->flags, VRF_TRAIN_STUCK)) SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
		ClrBit(v->flags, VRF_TRAIN_STUCK);
		return v;
	}

	/* TrainExitDir does not always produce the desired dir for depots and
	 * tunnels/bridges that is needed for UpdateSignalsOnSegment. */
	DiagDirection dir = TrainExitDir(v->direction, v->track);
	if (IsRailDepotTile(v->tile) || IsTileType(v->tile, MP_TUNNELBRIDGE)) dir = INVALID_DIAGDIR;

	if (UpdateSignalsOnSegment(v->tile, dir, v->owner) == SIGSEG_PBS || _settings_game.pf.reserve_paths) {
		/* If we are currently on a tile with conventional signals, we can't treat the
		 * current tile as a safe tile or we would enter a PBS block without a reservation. */
		bool first_tile_okay = !(IsTileType(v->tile, MP_RAILWAY) &&
			HasSignalOnTrackdir(v->tile, v->GetVehicleTrackdir()) &&
			!IsPbsSignal(GetSignalType(v->tile, FindFirstTrack(v->track))));

		/* If we are on a depot tile facing outwards, do not treat the current tile as safe. */
		if (IsRailDepotTile(v->tile) && TrackdirToExitdir(v->GetVehicleTrackdir()) == GetRailDepotDirection(v->tile)) first_tile_okay = false;

		if (IsRailStationTile(v->tile)) SetRailStationPlatformReservation(v->tile, TrackdirToExitdir(v->GetVehicleTrackdir()), true);
		if (TryPathReserve(v, false, first_tile_okay)) {
			/* Do a look-ahead now in case our current tile was already a safe tile. */
			CheckNextTrainTile(v);
		} else if (v->current_order.GetType() != OT_LOADING) {
			/* Do not wait for a way out when we're still loading */
			MarkTrainAsStuck(v);
		}
	} else if (HasBit(v->flags, VRF_TRAIN_STUCK)) {
		/* A train not inside a PBS block can't be stuck. */
		ClrBit(v->flags, VRF_TRAIN_STUCK);
		v->wait_counter = 0;
	}
	return v;
}

/**
 * Reverse train.
 * @param tile unused
 * @param flags type of operation
 * @param p1 train to reverse
 * @param p2 if true, reverse a unit in a train (needs to be in a depot)
 * @param text unused
 * @return the cost of this operation or an error
 */
CommandCost CmdReverseTrainDirection(TileIndex tile, DoCommandFlag flags, uint32 p1, uint32 p2, const char *text)
{
	Train *v = Train::GetIfValid(p1);
	if (v == NULL) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (p2 != 0) {
		/* turn a single unit around */

		if (v->IsMultiheaded()) {
			return_cmd_error(STR_ERROR_CAN_T_REVERSE_DIRECTION_RAIL_VEHICLE_MULTIPLE_UNITS);
		}

		Train *front = v->First();
		/* make sure the vehicle is stopped in the depot */
		if (!front->IsStoppedInDepot()) {
			return_cmd_error(STR_ERROR_TRAINS_CAN_ONLY_BE_ALTERED_INSIDE_A_DEPOT);
		}

		if (flags & DC_EXEC) {
			if (v->HasArticulatedPart()) {
				Train *a = v->GetLastEnginePart();
				Swap(a->engine_type, v->engine_type);
			}
			Train *t = v;
			do {
				ToggleBit(t->flags, VRF_REVERSE_DIRECTION);
				t = t->Next();
			} while (t != NULL && t->IsArticulatedPart());

			front->ConsistChanged(CCF_ARRANGE);
			SetWindowDirty(WC_VEHICLE_DEPOT, front->tile);
			SetWindowDirty(WC_VEHICLE_DETAILS, front->index);
			SetWindowDirty(WC_VEHICLE_VIEW, front->index);
			SetWindowClassesDirty(WC_TRAINS_LIST);
		}
	} else {
		/* turn the whole train around */
		if ((v->vehstatus & VS_CRASHED) || v->breakdown_ctr != 0) return CMD_ERROR;

		if (flags & DC_EXEC) {
			/* Properly leave the station if we are loading and won't be loading anymore */
			if (v->current_order.IsType(OT_LOADING)) {
				const Vehicle *last = v;
				while (last->Next() != NULL) last = last->Next();

				/* Neither end of the train in the station it is loading at --> leave the station.
				 * Reversing in place keeps loading, as the new front takes over the loading state. */
				StationID loading_at = v->last_station_visited;
				bool front_in = IsTileType(v->tile, MP_STATION) && GetStationIndex(v->tile) == loading_at;
				bool last_in = IsTileType(last->tile, MP_STATION) && GetStationIndex(last->tile) == loading_at;
				if (!front_in && !last_in) {
					v->LeaveStation();
				}
			}

			/* We cancel any 'skip signal at dangers' here */
			v->force_proceed = TFP_NONE;
			SetWindowDirty(WC_VEHICLE_VIEW, v->index);

			if (_settings_game.vehicle.train_acceleration_model != AM_ORIGINAL && v->cur_speed != 0) {
				ToggleBit(v->flags, VRF_REVERSING);
			} else {
				v->cur_speed = 0;
				v->SetLastSpeed();
				HideFillingPercent(&v->fill_percent_te_id);
				ReverseTrainDirection(v);
			}
		}
	}
	return CommandCost();
}

/**
 * Force a train through a red signal
 * @param tile unused
 * @param flags type of operation
 * @param p1 train to ignore the red signal
 * @param p2 unused
 * @param text unused
 * @return the cost of this operation or an error
 */
CommandCost CmdForceTrainProceed(TileIndex tile, DoCommandFlag flags, uint32 p1, uint32 p2, const char *text)
{
	Train *t = Train::GetIfValid(p1);
	if (t == NULL) return CMD_ERROR;

	if (!t->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(t->owner);
	if (ret.Failed()) return ret;


	if (flags & DC_EXEC) {
		/* If we are forced to proceed, cancel that order.
		 * If we are marked stuck we would want to force the train
		 * to proceed to the next signal. In the other cases we
		 * would like to pass the signal at danger and run till the
		 * next signal we encounter. */
		t->force_proceed = t->force_proceed == TFP_SIGNAL ? TFP_NONE : HasBit(t->flags, VRF_TRAIN_STUCK) || t->IsChainInDepot() ? TFP_STUCK : TFP_SIGNAL;
		SetWindowDirty(WC_VEHICLE_VIEW, t->index);
	}

	return CommandCost();
}

/* Check if the vehicle is compatible with the specified tile */
static inline bool CheckCompatibleRail(const Train *v, TileIndex tile)
{
	return IsTileOwner(tile, v->owner) &&
			(!v->IsPrimaryVehicle() || HasBit(v->compatible_railtypes, GetRailType(tile)));
}

bool TrainFitStation(const Train *v)
{
	if (!IsRailStationTile(v->tile)) return false;
	if (!IsRailStationTile(v->Last()->tile)) return false;
	StationID sid = GetStationIndex(v->tile);
	const Station *st = Station::Get(sid);
	int station_length = st->GetPlatformLength(v->tile, DirToDiagDir(ReverseDir(v->direction))) * TILE_SIZE;
	/* vehicle position is in the middle, 
	 * half vehicle size overlap is fine and solve corner case */
	return v->gcache.cached_total_length - (v->gcache.cached_veh_length + 1) / 2 - v->Last()->gcache.cached_veh_length / 2 <= station_length;
}

static bool CanDecouple(Train *v)
{
	if (!TrainFitStation(v)) return false; 
	if (CountVehiclesInVehicles(v) < 2) return false;
	if (v->GetNextUnit() == NULL) return false;
	//if (!TrainCheckIfLineContinuesAfterStation(v)) return false;
	return true;
}

uint GetDecoupleVehicleAuto(Train *v)
{
	uint engines_front = 0;
	uint engines_back = 0;
	uint pos = 1;
	bool has_wagons = false;
	bool multihead_front = false;
	for (Train *t = v; t != NULL; t = t->GetNextVehicle(), pos++) {
		if (t->IsEngine()) {
			if (t->IsMultiheaded()) {
				if (multihead_front) {
					return pos;
				}
				multihead_front = true;
			}
			if (has_wagons) {
				engines_back++;
			} else {
				engines_front++;
			}
		} else {
			has_wagons = true;
		}
	}
	if (engines_front > 0 && has_wagons) return engines_front;
	if (engines_back > 0 && has_wagons) return CountVehiclesInVehicles(v) - engines_back;
	return 1;
}

/** Does a train consist of locomotives only (no wagons)? */
static bool IsLocomotivesOnly(const Train *v)
{
	for (const Train *t = v; t != NULL; t = t->GetNextVehicle()) {
		if (!t->IsEngine() && !t->IsRearDualheaded()) return false;
	}
	return true;
}

/**
 * A decouple order with a fixed number of units, but the train is not longer
 * than that: there is nothing to decouple (e.g. the locomotives arriving alone).
 */
static bool NothingToDecouple(Train *v)
{
	const Order *decouple_order = v->GetOrder(v->cur_real_order_index + 1);
	if (decouple_order == NULL || !decouple_order->IsType(OT_DECOUPLE)) return false;
	uint num_decouple = decouple_order->GetNumDecouple();
	/* Automatic: locomotives alone (e.g. a pusher pair) are never split. */
	if (num_decouple == 0) return IsLocomotivesOnly(v);
	return num_decouple > 0 && CountVehiclesInVehicles(v) <= num_decouple;
}

static Train *GetDecoupleVehicle(Train *v)
{
	Order *decouple_order = v->orders.list->GetOrderAt(v->cur_real_order_index + 1);
	uint num_decouple = decouple_order->GetNumDecouple();
	/* Keep that many units: a train that is not longer stays whole. */
	if (num_decouple > 0 && CountVehiclesInVehicles(v) <= num_decouple) return NULL;
	/* Automatic: locomotives alone (e.g. a pusher pair) are never split. */
	if (num_decouple == 0 && IsLocomotivesOnly(v)) return NULL;
	if (num_decouple == 0) num_decouple = GetDecoupleVehicleAuto(v);
	Train *ret = v->GetNextVehicle();
	bool multihead_front = v->IsMultiheaded();
	
	for (uint i = 1; i < num_decouple && ret->GetNextVehicle() != NULL; i++) {
		if (multihead_front) {
			if (ret->IsRearDualheaded()) multihead_front = false;
		} else {
			if (ret->IsMultiheaded()) multihead_front = true;
		}
		ret = ret->GetNextVehicle();
	}
	if (multihead_front) return NULL;
	return ret;
}

static bool TryTrainDecouple(Train *v, Train *u)
{
	TrainList original_src;
	TrainList original_dst;

	MakeTrainBackup(original_src, v);
	//MakeTrainBackup(original_dst, u);
	Train *first_param = NULL;

	//ArrangeTrains(Train **dst_head, Train *dst, Train **src_head, Train *src, bool move_chain);	
	ArrangeTrains(&first_param, NULL, &v, u, true);

	bool ok = true;
	//ValidateTrains(Train *original_dst, Train *dst, Train *original_src, Train *src, bool check_limit)
	CommandCost ret = ValidateTrains(NULL, u, v, v, true);
	//CommandCost ret = CheckTrainAttachment(v);
	ok &= !ret.Failed();
	//ret = CheckTrainAttachment(u);
	//ok &= !ret.Failed();
	u->SetFrontWagon();
	ok &= u->ConsistChanged(CCF_ARRANGE_CHECK);
	ok &= v->ConsistChanged(CCF_ARRANGE_CHECK);
	u->ClearFrontWagon();
	
	if (!ok) {
		/* Restore the train we had. */
		RestoreTrainBackup(original_src);		
		v->ConsistChanged(CCF_ARRANGE_STATION);
		return false;
	}
	return true;
}

/**
 * Forget the own orders ("hard orders") of a wagon group kept on this vehicle,
 * if any. Which group the vehicle belongs to (group_anchor) is not changed.
 */
void Train::ClearHardOrders()
{
	Order *o = this->hard_orders;
	while (o != NULL) {
		Order *next = o->next;
		delete o;
		o = next;
	}
	this->hard_orders = NULL;
	this->hard_share_with = INVALID_VEHICLE;
	this->hard_real_index = 0;
	this->hard_impl_index = 0;
	this->hard_group = DEFAULT_GROUP;
}

/* ===== Wagon groups and their own ("hard") orders =====
 *
 * Every vehicle may belong to a wagon group. A group is identified by its
 * anchor, one of its vehicles, which keeps the group's own orders and the
 * last place it reached in them. The orders of a train are only a working
 * copy: when a train is decoupled or sorted, every part gets the own orders
 * of its group again. The own orders change only when the player edits the
 * orders of a train that is just that one group, and their position follows
 * the stations the group goes through.
 */

/**
 * The anchor of the wagon group of a vehicle.
 * @param u The vehicle.
 * @return The anchor, or NULL if the vehicle is not in a group (or its anchor is not in the same train).
 */
static Train *GroupAnchor(const Train *u)
{
	Train *a = Train::GetIfValid(u->group_anchor);
	if (a == NULL || a->group_anchor != a->index || a->hard_orders == NULL) return NULL;
	if (a->First() != u->First()) return NULL;
	return a;
}

/**
 * All wagon groups of a train.
 * @param t Front of the train.
 * @param anchors Gets their anchors, each once, in chain order.
 */
static void GetGroupAnchors(const Train *t, std::vector<Train *> &anchors)
{
	anchors.clear();
	for (const Train *u = t; u != NULL; u = u->Next()) {
		Train *a = GroupAnchor(u);
		if (a == NULL) continue;
		bool known = false;
		for (size_t i = 0; i < anchors.size(); i++) {
			if (anchors[i] == a) known = true;
		}
		if (!known) anchors.push_back(a);
	}
}

/**
 * Make the orders of a train (and its position in them) the own orders of a wagon group.
 * @param a The vehicle to keep them; becomes the anchor of the group.
 * @param t Front of the train.
 * @param with_group Also take the group (vehicle list) of the train.
 * @return false if there are no orders or they could not be copied.
 */
static bool SetHardOrdersFromTrain(Train *a, const Train *t, bool with_group)
{
	int num = t->GetNumOrders();
	if (num == 0 || !Order::CanAllocateItem(num)) return false;

	Order *first = NULL;
	Order *last = NULL;
	const Order *o;
	FOR_VEHICLE_ORDERS(t, o) {
		Order *copy = new Order();
		copy->AssignOrder(*o);
		copy->next = NULL;
		if (last == NULL) {
			first = copy;
		} else {
			last->next = copy;
		}
		last = copy;
	}

	GroupID group = a->hard_orders != NULL ? a->hard_group : DEFAULT_GROUP;
	a->ClearHardOrders();
	a->hard_orders = first;
	a->group_anchor = a->index;
	a->hard_real_index = t->cur_real_order_index;
	a->hard_impl_index = t->cur_implicit_order_index;
	a->hard_group = with_group ? t->group_id : group;
	for (const Vehicle *w = t->FirstShared(); w != NULL; w = w->NextShared()) {
		if (w != t) {
			a->hard_share_with = w->index;
			break;
		}
	}
	return true;
}

/**
 * Are the own orders of a group the same as the orders of a train?
 * Implicit orders are not counted.
 * @param a Anchor of the group.
 * @param t Front of the train.
 */
static bool HardOrdersMatchTrain(const Train *a, const Train *t)
{
	const Order *h = a->hard_orders;
	const Order *o = t->GetFirstOrder();
	for (;;) {
		while (h != NULL && h->IsType(OT_IMPLICIT)) h = h->next;
		while (o != NULL && o->IsType(OT_IMPLICIT)) o = o->next;
		if (h == NULL || o == NULL) return h == o;
		if (!h->Equals(*o)) return false;
		h = h->next;
		o = o->next;
	}
}

/**
 * Is a train just one wagon group? Vehicles not in any group may be with it,
 * but a locomotive not in a group never makes one with a group of wagons only.
 * @param t Front of the train.
 * @param anchor Gets the anchor of the group, NULL if no vehicle is in a group.
 */
static bool IsSingleGroupTrain(const Train *t, Train **anchor)
{
	Train *found = NULL;
	bool loose_engine = false;
	bool group_engine = false;
	for (const Train *u = t; u != NULL; u = u->Next()) {
		Train *a = GroupAnchor(u);
		if (a == NULL) {
			if (u->IsEngine()) loose_engine = true;
			continue;
		}
		if (found != NULL && a != found) return false;
		found = a;
		if (u->IsEngine()) group_engine = true;
	}
	if (found != NULL && loose_engine && !group_engine) return false;
	*anchor = found;
	return true;
}

/**
 * Bring the group of a train that is just one wagon group up to date:
 * vehicles not in a group join it, and a train without any group becomes one,
 * with its orders as its own orders.
 * @param t Front of the train.
 * @param edited The player changed the orders: they become the own orders of the group.
 */
static void UpdateSingleGroup(Train *t, bool edited)
{
	Train *a;
	if (!IsSingleGroupTrain(t, &a)) return;
	if (a == NULL) {
		if (!SetHardOrdersFromTrain(t, t, true)) return;
		a = t;
	} else if (edited) {
		SetHardOrdersFromTrain(a, t, true);
	}
	for (Train *u = t; u != NULL; u = u->Next()) {
		if (GroupAnchor(u) == NULL) u->group_anchor = a->index;
	}
}

/**
 * The groups whose own orders a train runs on right now take over its position in them.
 * @param t Front of the train.
 */
static void SyncRunningGroups(Train *t)
{
	if (t->GetNumOrders() == 0) return;
	Train *single = NULL;
	if (!IsSingleGroupTrain(t, &single)) single = NULL;
	std::vector<Train *> anchors;
	GetGroupAnchors(t, anchors);
	for (size_t i = 0; i < anchors.size(); i++) {
		if (HardOrdersMatchTrain(anchors[i], t)) SetHardOrdersFromTrain(anchors[i], t, anchors[i] == single);
	}
}

/**
 * A train is going to be coupled to another one: make sure its groups know
 * their own orders and where they are in them.
 * @param t Front of the train.
 */
static void PrepareGroupsForCouple(Train *t)
{
	UpdateSingleGroup(t, false);
	SyncRunningGroups(t);
}

/**
 * The player changed the orders of a vehicle. For every train with these
 * (shared) orders that is just one wagon group, they are the own orders of
 * the group from now on.
 * @param v The vehicle.
 */
void TrainOrdersEditedByPlayer(Vehicle *v)
{
	if (v == NULL || v->type != VEH_TRAIN || !v->IsPrimaryVehicle()) return;
	for (Vehicle *w = v->FirstShared(); w != NULL; w = w->NextShared()) {
		if (w->type == VEH_TRAIN && w->IsPrimaryVehicle()) UpdateSingleGroup(Train::From(w), true);
	}
}

/**
 * Move the own orders of a group to another of its vehicles.
 * @param from The anchor now.
 * @param to The new anchor.
 */
static void MoveHardOrders(Train *from, Train *to)
{
	if (from == to) return;
	to->ClearHardOrders();
	to->hard_orders = from->hard_orders;
	to->hard_share_with = from->hard_share_with;
	to->hard_real_index = from->hard_real_index;
	to->hard_impl_index = from->hard_impl_index;
	to->hard_group = from->hard_group;
	to->group_anchor = to->index;
	from->hard_orders = NULL;
	from->ClearHardOrders();
}

/**
 * A train was just cut in two. A wagon group that was cut apart stays a group
 * in the part with its locomotive, or else in the part with more of its
 * vehicles; its vehicles in the other part are not in a group any more.
 * @param a Front of one part.
 * @param b Front of the other part.
 */
static void SettleCutGroups(Train *a, Train *b)
{
	std::vector<VehicleID> ids;
	for (int side = 0; side < 2; side++) {
		for (Train *u = side == 0 ? a : b; u != NULL; u = u->Next()) {
			if (u->group_anchor == INVALID_VEHICLE) continue;
			bool known = false;
			for (size_t i = 0; i < ids.size(); i++) {
				if (ids[i] == u->group_anchor) known = true;
			}
			if (!known) ids.push_back(u->group_anchor);
		}
	}

	for (size_t i = 0; i < ids.size(); i++) {
		VehicleID id = ids[i];
		Train *anchor = Train::GetIfValid(id);
		if (anchor == NULL || anchor->group_anchor != id || anchor->hard_orders == NULL) continue;
		Train *anchor_part = anchor->First();
		if (anchor_part != a && anchor_part != b) continue;

		uint units[2] = { 0, 0 };
		bool engine[2] = { false, false };
		Train *first_in[2] = { NULL, NULL };
		for (int side = 0; side < 2; side++) {
			for (Train *u = side == 0 ? a : b; u != NULL; u = u->Next()) {
				if (u->group_anchor != id) continue;
				if (first_in[side] == NULL) first_in[side] = u;
				if (!u->IsArticulatedPart()) units[side]++;
				if (u->IsEngine()) engine[side] = true;
			}
		}
		if (first_in[0] == NULL || first_in[1] == NULL) continue; // not cut apart

		int keep;
		if (engine[0] != engine[1]) {
			keep = engine[0] ? 0 : 1;
		} else if (units[0] != units[1]) {
			keep = units[0] > units[1] ? 0 : 1;
		} else {
			keep = anchor_part == a ? 0 : 1;
		}
		Train *keep_front = keep == 0 ? a : b;
		Train *drop_front = keep == 0 ? b : a;

		if (anchor_part != keep_front) {
			Train *n = first_in[keep];
			MoveHardOrders(anchor, n);
			for (Train *u = keep_front; u != NULL; u = u->Next()) {
				if (u->group_anchor == id) u->group_anchor = n->index;
			}
		}
		for (Train *u = drop_front; u != NULL; u = u->Next()) {
			if (u->group_anchor == id) u->group_anchor = INVALID_VEHICLE;
		}
	}
}

/**
 * The group whose own orders a part of a decoupled train gets: the group of
 * a locomotive in the part (the one nearest to the cut), otherwise the group
 * at the cut.
 * @param cut_end The vehicle of the part at the cut.
 * @param inwards_next Walk into the part with Next() (else with Previous()).
 * @return The anchor of the group, or NULL.
 */
static Train *PartLeaderGroup(Train *cut_end, bool inwards_next)
{
	for (Train *u = cut_end; u != NULL; u = inwards_next ? u->Next() : u->Previous()) {
		if (!u->IsEngine()) continue;
		Train *a = GroupAnchor(u);
		if (a != NULL) return a;
	}
	return GroupAnchor(cut_end);
}

/**
 * Does the order list of a vehicle still look like the saved orders?
 * @param v The vehicle.
 * @param saved First saved order.
 * @return true if both have the same orders.
 */
static bool OrdersMatchSaved(const Vehicle *v, const Order *saved)
{
	const Order *o = v->GetFirstOrder();
	while (o != NULL && saved != NULL) {
		if (!o->Equals(*saved)) return false;
		o = o->next;
		saved = saved->next;
	}
	return o == NULL && saved == NULL;
}

/**
 * Is the destination of a saved order still there?
 * @param o The order.
 * @param owner Owner of the train.
 * @return false if the order points to something that was removed.
 */
static bool IsSavedOrderDestinationValid(const Order *o, Owner owner)
{
	switch (o->GetType()) {
		case OT_GOTO_STATION:
		case OT_IMPLICIT:
			return Station::IsValidID(o->GetDestination());
		case OT_GOTO_WAYPOINT:
			return Waypoint::IsValidID(o->GetDestination());
		case OT_GOTO_DEPOT:
			if (o->GetDepotActionType() & ODATFB_NEAREST_DEPOT) return true;
			return Depot::IsValidID(o->GetDestination());
		default:
			return true;
	}
}

/** First part of the articulated vehicle a vehicle belongs to. */
static Train *UnitHead(const Train *x)
{
	while (x->IsArticulatedPart() && x->Previous() != NULL) x = x->Previous();
	return const_cast<Train *>(x);
}

/** Last part of the articulated vehicle a vehicle belongs to. */
static Train *UnitTail(const Train *x)
{
	while (x->Next() != NULL && x->Next()->IsArticulatedPart()) x = x->Next();
	return const_cast<Train *>(x);
}

/** Is a vehicle (by index) part of the articulated vehicle of \a x? */
static bool UnitHas(const Train *x, VehicleID id)
{
	for (const Train *u = UnitHead(x); u != NULL; u = u->Next()) {
		if (u->index == id) return true;
		if (u->Next() == NULL || !u->Next()->IsArticulatedPart()) break;
	}
	return false;
}

/**
 * Give a train (or a part of one) the own orders of a wagon group as its orders.
 * The group keeps them.
 * @param t Front of the train.
 * @param a Anchor of the group.
 * @param skip_wait Continue after the last place reached when that is a station or a coupling order.
 * @return true if the orders were set.
 */
static bool RestoreHardOrders(Train *t, const Train *a, bool skip_wait = true)
{
	int num = 0;
	for (const Order *o = a->hard_orders; o != NULL; o = o->next) num++;
	if (num == 0) return false;

	/* Copy what is needed: the anchor may be part of the train itself. */
	VehicleID share_id = a->hard_share_with;
	VehicleOrderID real = a->hard_real_index;
	VehicleOrderID impl = a->hard_impl_index;
	GroupID g = a->hard_group;

	/* Share again with the vehicle it shared with, if that one still has the same orders. */
	Vehicle *share = Vehicle::GetIfValid(share_id);
	bool can_share = share != NULL && share != t && share->type == VEH_TRAIN && share->IsPrimaryVehicle() &&
			share->owner == t->owner && share->orders.list != NULL && OrdersMatchSaved(share, a->hard_orders);
	/* The order list of the train is deleted below, so a new one is needed when not sharing. */
	if (!can_share && (!Order::CanAllocateItem(num) || !OrderList::CanAllocateItem())) return false;

	DeleteVehicleOrders(t, false, true);
	t->current_order.Free();

	if (can_share) {
		t->orders.list = share->orders.list;
		t->AddToShared(share);
	} else {
		int index = 0;
		for (const Order *o = a->hard_orders; o != NULL; o = o->next, index++) {
			Order *copy = new Order();
			copy->AssignOrder(*o);
			if (!IsSavedOrderDestinationValid(copy, t->owner)) copy->MakeDummy();
			InsertOrder(t, copy, index);
		}
		/* InsertOrder moves the 'skip to' of conditional orders whenever an
		 * order is inserted before it; here the list is just built up, so put
		 * back the targets as they were saved. */
		const Order *saved = a->hard_orders;
		for (Order *o = t->GetFirstOrder(); o != NULL && saved != NULL; o = o->next, saved = saved->next) {
			if (o->IsType(OT_CONDITIONAL) && saved->IsType(OT_CONDITIONAL)) {
				VehicleOrderID skip = saved->GetConditionSkipToOrder();
				o->SetConditionSkipToOrder(skip < num ? skip : 0);
			}
		}
	}

	/* Continue after the last place reached: a station, or where it was coupled. */
	t->cur_real_order_index = real < t->GetNumOrders() ? real : 0;
	t->cur_implicit_order_index = impl < t->GetNumOrders() ? impl : 0;
	const Order *current = t->GetOrder(t->cur_real_order_index);
	if (skip_wait && current != NULL && (current->IsType(OT_WAIT_COUPLE) || current->IsType(OT_GOTO_COUPLE) || current->IsType(OT_GOTO_STATION))) t->IncrementImplicitOrderIndex();

	if (!IsDefaultGroupID(g) && Group::IsValidID(g) && Group::Get(g)->owner == t->owner && Group::Get(g)->vehicle_type == VEH_TRAIN) {
		GroupStatistics::CountVehicle(t, -1);
		SetTrainGroupID(t, g);
		GroupStatistics::CountVehicle(t, 1);
	}

	InvalidateVehicleOrder(t, VIWD_REMOVE_ALL_ORDERS);
	return true;
}

void InheritWaitForCoupleOrders(Train *v, Train *u)
{
	if (!Order::CanAllocateItem(3)) return;
	
	Order *station_order = new Order();
	Order *station_decouple_order = new Order();
	Order *wait_for_couple_order = new Order();
	Order *copy_destination = NULL;

	station_order->AssignOrder(v->current_order);
	station_decouple_order->AssignOrder(*v->orders.list->GetOrderAt(v->cur_real_order_index + 1));
	wait_for_couple_order->MakeWaitCouple();

	OrderIDStack next_station = v->orders.list->GetNextStoppingOrder(v);
	if (!next_station.IsEmpty() && Order::CanAllocateItem()) {
		copy_destination = new Order();
		copy_destination->AssignOrder(*Order::Get(next_station.Pop()));
		copy_destination->SetDecouple(ODF_NOTHING);
	}
	if (v == u) DeleteVehicleOrders(v, false, true);

	if (u->orders.list == NULL && !OrderList::CanAllocateItem()) return;

	InsertOrder(u, station_order, 0);
	InsertOrder(u, station_decouple_order, 1);
	InsertOrder(u, wait_for_couple_order, 2);
	if (copy_destination != NULL) InsertOrder(u, copy_destination, 3);
}

void CreateWaitForCoupleOrder(Train *v)
{
	if (v->orders.list == NULL && !OrderList::CanAllocateItem()) return;
	if (!Order::CanAllocateItem()) return;

	Order *wait_for_couple_order = new Order();
	wait_for_couple_order->MakeWaitCouple();
	InsertOrder(v, wait_for_couple_order, 0);
}

enum DecoupleLoad {
	DECOUPLE_NO_LOAD     = 0,
	DECOUPLE_LOAD_FIRST  = 1,
	DECOUPLE_LOAD_SECOND = 1 << 1,
	DECOUPLE_LOAD_BOTH   = DECOUPLE_LOAD_FIRST | DECOUPLE_LOAD_SECOND,
};
DECLARE_ENUM_AS_BIT_SET(DecoupleLoad)

/**
 * A part got its own orders back. When its next order is the station it is
 * standing in (the journey it was coupled for ends here), stop there right
 * away instead of driving off and coming back.
 * @param t Front of the part.
 * @return true if the part should start loading here.
 */
static bool OwnOrdersStopHere(Train *t)
{
	if (!t->current_order.IsType(OT_GOTO_STATION)) return false;
	if (t->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) return false;
	StationID station = t->current_order.GetDestination();
	if (!IsRailStationTile(t->tile) || GetStationIndex(t->tile) != station) return false;
	/* Setting the order cleared this; loading needs it. */
	t->last_station_visited = station;
	return true;
}

void SplitOrders(Train *v, Train *u, DecoupleLoad &load_trains)
{
	Order *after_decouple_flags = v->orders.list->GetOrderAt(v->cur_real_order_index + 1);
	assert(after_decouple_flags->GetType() == OT_DECOUPLE);

	/* Copy the flags; the order itself may go away when the first part changes its orders. */
	OrderDecoupleOrdersFlags first_type = after_decouple_flags->GetDecoupleFirstOrdersType();
	OrderDecoupleOrdersFlags second_type = after_decouple_flags->GetDecoupleSecondOrdersType();

	/* The wagon groups whose own orders the parts get ("Own orders"). */
	Train *first_src = NULL;
	Train *second_src = NULL;
	if (v != u) {
		first_src = PartLeaderGroup(v->Last(), false);
		second_src = PartLeaderGroup(u, true);
		/* The second part is a new train: no order index left over from an earlier life as a train. */
		u->cur_real_order_index = 0;
		u->cur_implicit_order_index = 0;
	}

	if (v != u) {
		if (second_type == ODOF_OWN_ORDERS) {
			bool restored = second_src != NULL && RestoreHardOrders(u, second_src);
			if (!restored) {
				/* Not in a group with own orders: just wait. */
				CreateWaitForCoupleOrder(u);
			}
			ProcessOrders(u);
			if (restored && OwnOrdersStopHere(u)) load_trains |= DECOUPLE_LOAD_SECOND;
		}
		switch (second_type == ODOF_OWN_ORDERS ? ODOF_END : second_type) {
			case ODOF_END: break; // handled above
			case ODOF_KEEP_ORDERS:
				load_trains |= DECOUPLE_LOAD_SECOND;
				u->orders.list = v->orders.list;
				u->AddToShared(v);
				u->cur_real_order_index = v->cur_real_order_index;
				u->cur_implicit_order_index = v->cur_implicit_order_index;
				u->current_order = v->current_order;
				break;
			case ODOF_KEEP_ORDERS_NO_LOAD:
				u->orders.list = v->orders.list;
				u->AddToShared(v);
				u->cur_real_order_index = v->cur_real_order_index;
				u->cur_implicit_order_index = v->cur_implicit_order_index;
				u->current_order = v->current_order;
				u->IncrementImplicitOrderIndex();
				break;
			case ODOF_INHERIT_ORDERS:
				load_trains |= DECOUPLE_LOAD_SECOND;
				InheritWaitForCoupleOrders(v, u);
				break;
			case ODOF_WAIT_FOR_COUPLE:
				CreateWaitForCoupleOrder(u);
				break;
			default: NOT_REACHED();
		}
		if (second_type != ODOF_OWN_ORDERS) ProcessOrders(u);
	}

	switch (first_type) {
		case ODOF_KEEP_ORDERS:
			load_trains |= DECOUPLE_LOAD_FIRST;
			break;
		case ODOF_KEEP_ORDERS_NO_LOAD:
			v->IncrementImplicitOrderIndex();
			break;
		case ODOF_INHERIT_ORDERS:
			load_trains |= DECOUPLE_LOAD_FIRST;
			InheritWaitForCoupleOrders(v, v);
			break;
		case ODOF_WAIT_FOR_COUPLE:
			DeleteVehicleOrders(v, false, true);
			CreateWaitForCoupleOrder(v);
			break;
		case ODOF_OWN_ORDERS:
			if (first_src == NULL || !RestoreHardOrders(v, first_src)) {
				DeleteVehicleOrders(v, false, true);
				CreateWaitForCoupleOrder(v);
				first_src = NULL;
			}
			break;
		default: NOT_REACHED();
	}
	ProcessOrders(v);
	if (first_type == ODOF_OWN_ORDERS && first_src != NULL && OwnOrdersStopHere(v)) load_trains |= DECOUPLE_LOAD_FIRST;
}

static Train *DecoupleTrain(Train *v)
{
	if (!CanDecouple(v)) return v;

	Train *u = GetDecoupleVehicle(v);
	if (u == NULL) return v;

	if (!TryTrainDecouple(v, u)) return v;

	if (u->IsEngine()) {
		u->SetFrontEngine();
		u->vehstatus &= ~VS_STOPPED;
	} else {
		u->SetFrontWagon();
	}
	SetTrainGroupID(u, DEFAULT_GROUP);
	GroupStatistics::CountVehicle(v, -1);

	GroupStatistics::CountVehicle(v, 1);
	GroupStatistics::CountVehicle(u, 1);

	NormaliseTrainHead(u, CCF_ARRANGE_STATION);
	NormaliseTrainHead(v, CCF_ARRANGE_STATION);

	/* A wagon group cut apart stays a group in one of the parts only. */
	SettleCutGroups(v, u);

	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
	return u;
}

/**
 * Try to find a depot nearby.
 * @param v %Train that wants a depot.
 * @param max_distance Maximal search distance.
 * @return Information where the closest train depot is located.
 * @pre The given vehicle must not be crashed!
 */
static FindDepotData FindClosestTrainDepot(Train *v, int max_distance)
{
	assert(!(v->vehstatus & VS_CRASHED));

	if (IsRailDepotTile(v->tile)) return FindDepotData(v->tile, 0);

	PBSTileInfo origin = FollowTrainReservation(v);
	if (IsRailDepotTile(origin.tile)) return FindDepotData(origin.tile, 0);

	switch (_settings_game.pf.pathfinder_for_trains) {
		case VPF_NPF: return NPFTrainFindNearestDepot(v, max_distance);
		case VPF_YAPF: return YapfTrainFindNearestDepot(v, max_distance);

		default: NOT_REACHED();
	}
}

/**
 * Locate the closest depot for this consist, and return the information to the caller.
 * @param location [out]    If not \c NULL and a depot is found, store its location in the given address.
 * @param destination [out] If not \c NULL and a depot is found, store its index in the given address.
 * @param reverse [out]     If not \c NULL and a depot is found, store reversal information in the given address.
 * @return A depot has been found.
 */
bool Train::FindClosestDepot(TileIndex *location, DestinationID *destination, bool *reverse)
{
	FindDepotData tfdd = FindClosestTrainDepot(this, 0);
	if (tfdd.best_length == UINT_MAX) return false;

	if (location    != NULL) *location    = tfdd.tile;
	if (destination != NULL) *destination = GetDepotIndex(tfdd.tile);
	if (reverse     != NULL) *reverse     = tfdd.reverse;

	return true;
}

/** Play a sound for a train leaving the station. */
void Train::PlayLeaveStationSound() const
{
	static const SoundFx sfx[] = {
		SND_04_TRAIN,
		SND_0A_TRAIN_HORN,
		SND_0A_TRAIN_HORN,
		SND_47_MAGLEV_2,
		SND_41_MAGLEV
	};

	if (PlayVehicleSound(this, VSE_START)) return;

	EngineID engtype = this->engine_type;
	SndPlayVehicleFx(sfx[RailVehInfo(engtype)->engclass], this);
}

/**
 * Check if the train is on the last reserved tile and try to extend the path then.
 * @param v %Train that needs its path extended.
 */
static void CheckNextTrainTile(Train *v)
{
	/* Don't do any look-ahead if path_backoff_interval is 255. */
	if (_settings_game.pf.path_backoff_interval == 255) return;

	/* Exit if we are inside a depot. */
	if (v->track == TRACK_BIT_DEPOT) return;

	switch (v->current_order.GetType()) {
		/* Exit if we reached our destination depot. */
		case OT_GOTO_DEPOT:
			if (v->tile == v->dest_tile) return;
			break;

		case OT_GOTO_WAYPOINT:
			/* If we reached our waypoint, make sure we see that. */
			if (IsRailWaypointTile(v->tile) && GetStationIndex(v->tile) == v->current_order.GetDestination()) ProcessOrders(v);
			break;

		case OT_NOTHING:
		case OT_LEAVESTATION:
		case OT_LOADING:
			/* Exit if the current order doesn't have a destination, but the train has orders. */
			if (v->GetNumOrders() > 0) return;
			break;

		default:
			break;
	}
	/* Exit if we are on a station tile and are going to stop. */
	if (IsRailStationTile(v->tile) && v->current_order.ShouldStopAtStation(v, GetStationIndex(v->tile))) return;

	Trackdir td = v->GetVehicleTrackdir();

	/* On a tile with a red non-pbs signal, don't look ahead. */
	if (IsTileType(v->tile, MP_RAILWAY) && HasSignalOnTrackdir(v->tile, td) &&
			!IsPbsSignal(GetSignalType(v->tile, TrackdirToTrack(td))) &&
			GetSignalStateByTrackdir(v->tile, td) == SIGNAL_STATE_RED) return;

	CFollowTrackRail ft(v);
	if (!ft.Follow(v->tile, td)) return;

	if (!HasReservedTracks(ft.m_new_tile, TrackdirBitsToTrackBits(ft.m_new_td_bits))) {
		/* Next tile is not reserved. */
		if (KillFirstBit(ft.m_new_td_bits) == TRACKDIR_BIT_NONE) {
			if (HasPbsSignalOnTrackdir(ft.m_new_tile, FindFirstTrackdir(ft.m_new_td_bits))) {
				/* If the next tile is a PBS signal, try to make a reservation. */
				TrackBits tracks = TrackdirBitsToTrackBits(ft.m_new_td_bits);
				if (_settings_game.pf.forbid_90_deg) {
					tracks &= ~TrackCrossesTracks(TrackdirToTrack(ft.m_old_td));
				}
				ChooseTrainTrack(v, ft.m_new_tile, ft.m_exitdir, tracks, false, NULL, false);
			}
		}
	}
}

/**
 * Will the train stay in the depot the next tick?
 * @param v %Train to check.
 * @return True if it stays in the depot, false otherwise.
 */
static bool CheckTrainStayInDepot(Train *v)
{
	/* bail out if not all wagons are in the same depot or not in a depot at all */
	for (const Train *u = v; u != NULL; u = u->Next()) {
		if (u->track != TRACK_BIT_DEPOT || u->tile != v->tile) return false;
	}

	/* if the train got no power, then keep it in the depot */
	if (v->gcache.cached_power == 0) {
		v->vehstatus |= VS_STOPPED;
		SetWindowDirty(WC_VEHICLE_DEPOT, v->tile);
		return true;
	}

	SigSegState seg_state;

	if (v->force_proceed == TFP_NONE) {
		/* force proceed was not pressed */
		if (++v->wait_counter < 37) {
			SetWindowClassesDirty(WC_TRAINS_LIST);
			return true;
		}

		v->wait_counter = 0;

		seg_state = _settings_game.pf.reserve_paths ? SIGSEG_PBS : UpdateSignalsOnSegment(v->tile, INVALID_DIAGDIR, v->owner);
		if (seg_state == SIGSEG_FULL || HasDepotReservation(v->tile)) {
			/* Full and no PBS signal in block or depot reserved, can't exit. */
			SetWindowClassesDirty(WC_TRAINS_LIST);
			return true;
		}
	} else {
		seg_state = _settings_game.pf.reserve_paths ? SIGSEG_PBS : UpdateSignalsOnSegment(v->tile, INVALID_DIAGDIR, v->owner);
	}

	/* We are leaving a depot, but have to go to the exact same one; re-enter */
	if (v->current_order.IsType(OT_GOTO_DEPOT) && v->tile == v->dest_tile) {
		/* We need to have a reservation for this to work. */
		if (HasDepotReservation(v->tile)) return true;
		SetDepotReservation(v->tile, true);
		VehicleEnterDepot(v);
		return true;
	}

	/* Only leave when we can reserve a path to our destination. */
	if (seg_state == SIGSEG_PBS && !TryPathReserve(v) && v->force_proceed == TFP_NONE) {
		/* No path and no force proceed. */
		SetWindowClassesDirty(WC_TRAINS_LIST);
		MarkTrainAsStuck(v);
		return true;
	}

	SetDepotReservation(v->tile, true);
	if (_settings_client.gui.show_track_reservation) MarkTileDirtyByTile(v->tile);

	VehicleServiceInDepot(v);
	SetWindowClassesDirty(WC_TRAINS_LIST);
	v->PlayLeaveStationSound();

	v->track = TRACK_BIT_X;
	if (v->direction & 2) v->track = TRACK_BIT_Y;

	v->vehstatus &= ~VS_HIDDEN;
	v->cur_speed = 0;

	v->UpdateViewport(true, true);
	v->UpdatePosition();
	UpdateSignalsOnSegment(v->tile, INVALID_DIAGDIR, v->owner);
	v->UpdateAcceleration();
	InvalidateWindowData(WC_VEHICLE_DEPOT, v->tile);

	return false;
}

/**
 * Clear the reservation of \a tile that was just left by a wagon on \a track_dir.
 * @param v %Train owning the reservation.
 * @param tile Tile with reservation to clear.
 * @param track_dir Track direction to clear.
 */
static void ClearPathReservation(const Train *v, TileIndex tile, Trackdir track_dir)
{
	DiagDirection dir = TrackdirToExitdir(track_dir);

	if (IsTileType(tile, MP_TUNNELBRIDGE)) {
		/* Are we just leaving a tunnel/bridge? */
		if (GetTunnelBridgeDirection(tile) == ReverseDiagDir(dir)) {
			TileIndex end = GetOtherTunnelBridgeEnd(tile);

			if (TunnelBridgeIsFree(tile, end, v).Succeeded()) {
				/* Free the reservation only if no other train is on the tiles. */
				SetTunnelBridgeReservation(tile, false);
				SetTunnelBridgeReservation(end, false);

				if (_settings_client.gui.show_track_reservation) {
					if (IsBridge(tile)) {
						MarkBridgeDirty(tile);
					} else {
						MarkTileDirtyByTile(tile);
						MarkTileDirtyByTile(end);
					}
				}
			}
		}
	} else if (IsRailStationTile(tile)) {
		TileIndex new_tile = TileAddByDiagDir(tile, dir);
		/* If the new tile is not a further tile of the same station, we
		 * clear the reservation for the whole platform. */
		if (!IsCompatibleTrainStationTile(new_tile, tile)) {
			if (IsRailStationPlatformFree(v, tile, ReverseDiagDir(dir))) {
				SetRailStationPlatformReservation(tile, ReverseDiagDir(dir), false);
			}
		}
	} else {
		/* Any other tile */
		UnreserveRailTrack(tile, TrackdirToTrack(track_dir));
	}
}

/**
 * Free the reserved path in front of a vehicle.
 * @param v %Train owning the reserved path.
 */
void FreeTrainTrackReservation(const Train *v)
{
	assert(v->IsPrimaryVehicle());

	TileIndex tile = v->tile;
	Trackdir  td = v->GetVehicleTrackdir();
	bool      free_tile = !(IsRailStationTile(v->tile) || IsTileType(v->tile, MP_TUNNELBRIDGE));
	StationID station_id = IsRailStationTile(v->tile) ? GetStationIndex(v->tile) : INVALID_STATION;

	/* Can't be holding a reservation if we enter a depot. */
	if (IsRailDepotTile(tile) && TrackdirToExitdir(td) != GetRailDepotDirection(tile)) return;
	if (v->track == TRACK_BIT_DEPOT) {
		/* Front engine is in a depot. We enter if some part is not in the depot. */
		for (const Train *u = v; u != NULL; u = u->Next()) {
			if (u->track != TRACK_BIT_DEPOT || u->tile != v->tile) return;
		}
	}
	/* Don't free reservation if it's not ours. */
	if (TracksOverlap(GetReservedTrackbits(tile) | TrackToTrackBits(TrackdirToTrack(td)))) return;

	CFollowTrackRail ft(v, GetRailTypeInfo(v->railtype)->compatible_railtypes);
	while (ft.Follow(tile, td)) {
		tile = ft.m_new_tile;
		TrackdirBits bits = ft.m_new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(tile));
		td = RemoveFirstTrackdir(&bits);
		assert(bits == TRACKDIR_BIT_NONE);

		if (!IsValidTrackdir(td)) break;

		if (IsTileType(tile, MP_RAILWAY)) {
			if (HasSignalOnTrackdir(tile, td) && !IsPbsSignal(GetSignalType(tile, TrackdirToTrack(td)))) {
				/* Conventional signal along trackdir: remove reservation and stop. */
				UnreserveRailTrack(tile, TrackdirToTrack(td));
				break;
			}
			if (HasPbsSignalOnTrackdir(tile, td)) {
				if (GetSignalStateByTrackdir(tile, td) == SIGNAL_STATE_RED) {
					/* Red PBS signal? Can't be our reservation, would be green then. */
					break;
				} else {
					/* Turn the signal back to red. */
					SetSignalStateByTrackdir(tile, td, SIGNAL_STATE_RED);
					MarkTileDirtyByTile(tile);
				}
			} else if (HasSignalOnTrackdir(tile, ReverseTrackdir(td)) && IsOnewaySignal(tile, TrackdirToTrack(td))) {
				break;
			}
		}

		/* Don't free first station/bridge/tunnel if we are on it. */
		if (free_tile || (!(ft.m_is_station && GetStationIndex(ft.m_new_tile) == station_id) && !ft.m_is_tunnel && !ft.m_is_bridge)) ClearPathReservation(v, tile, td);

		free_tile = true;
	}
}

static const byte _initial_tile_subcoord[6][4][3] = {
{{ 15, 8, 1 }, { 0, 0, 0 }, { 0, 8, 5 }, { 0,  0, 0 }},
{{  0, 0, 0 }, { 8, 0, 3 }, { 0, 0, 0 }, { 8, 15, 7 }},
{{  0, 0, 0 }, { 7, 0, 2 }, { 0, 7, 6 }, { 0,  0, 0 }},
{{ 15, 8, 2 }, { 0, 0, 0 }, { 0, 0, 0 }, { 8, 15, 6 }},
{{ 15, 7, 0 }, { 8, 0, 4 }, { 0, 0, 0 }, { 0,  0, 0 }},
{{  0, 0, 0 }, { 0, 0, 0 }, { 0, 8, 4 }, { 7, 15, 0 }},
};

/**
 * Perform pathfinding for a train.
 *
 * @param v The train
 * @param tile The tile the train is about to enter
 * @param enterdir Diagonal direction the train is coming from
 * @param tracks Usable tracks on the new tile
 * @param path_found [out] Whether a path has been found or not.
 * @param do_track_reservation Path reservation is requested
 * @param dest [out] State and destination of the requested path
 * @return The best track the train should follow
 */
static Track DoTrainPathfind(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool &path_found, bool do_track_reservation, PBSTileInfo *dest)
{
	switch (_settings_game.pf.pathfinder_for_trains) {
		case VPF_NPF: return NPFTrainChooseTrack(v, tile, enterdir, tracks, path_found, do_track_reservation, dest);
		case VPF_YAPF: return YapfTrainChooseTrack(v, tile, enterdir, tracks, path_found, do_track_reservation, dest);
		default: NOT_REACHED();
	}
}

static Track DoTrainCouplePathfind(const Train *v, bool do_track_reservation)
{
	switch (_settings_game.pf.pathfinder_for_trains) {
		case VPF_NPF: return INVALID_TRACK; //NPFTrainCoupleTrack(v, do_track_reservation);
		case VPF_YAPF: return YapfTrainCoupleTrack(v, !do_track_reservation);
		default: NOT_REACHED();
	}
}

/**
 * Extend a train path as far as possible. Stops on encountering a safe tile,
 * another reservation or a track choice.
 * @return INVALID_TILE indicates that the reservation failed.
 */
static PBSTileInfo ExtendTrainReservation(const Train *v, TrackBits *new_tracks, DiagDirection *enterdir)
{
	PBSTileInfo origin = FollowTrainReservation(v);

	CFollowTrackRail ft(v);

	TileIndex tile = origin.tile;
	Trackdir  cur_td = origin.trackdir;
	while (ft.Follow(tile, cur_td)) {
		if (KillFirstBit(ft.m_new_td_bits) == TRACKDIR_BIT_NONE) {
			/* Possible signal tile. */
			if (HasOnewaySignalBlockingTrackdir(ft.m_new_tile, FindFirstTrackdir(ft.m_new_td_bits))) break;
		}

		if (_settings_game.pf.forbid_90_deg) {
			ft.m_new_td_bits &= ~TrackdirCrossesTrackdirs(ft.m_old_td);
			if (ft.m_new_td_bits == TRACKDIR_BIT_NONE) break;
		}

		/* Station, depot or waypoint are a possible target. */
		bool target_seen = ft.m_is_station || (IsTileType(ft.m_new_tile, MP_RAILWAY) && !IsPlainRail(ft.m_new_tile));
		if (target_seen || KillFirstBit(ft.m_new_td_bits) != TRACKDIR_BIT_NONE) {
			/* Choice found or possible target encountered.
			 * On finding a possible target, we need to stop and let the pathfinder handle the
			 * remaining path. This is because we don't know if this target is in one of our
			 * orders, so we might cause pathfinding to fail later on if we find a choice.
			 * This failure would cause a bogous call to TryReserveSafePath which might reserve
			 * a wrong path not leading to our next destination. */
			if (HasReservedTracks(ft.m_new_tile, TrackdirBitsToTrackBits(TrackdirReachesTrackdirs(ft.m_old_td)))) break;

			/* If we did skip some tiles, backtrack to the first skipped tile so the pathfinder
			 * actually starts its search at the first unreserved tile. */
			if (ft.m_tiles_skipped != 0) ft.m_new_tile -= TileOffsByDiagDir(ft.m_exitdir) * ft.m_tiles_skipped;

			/* Choice found, path valid but not okay. Save info about the choice tile as well. */
			if (new_tracks != NULL) *new_tracks = TrackdirBitsToTrackBits(ft.m_new_td_bits);
			if (enterdir != NULL) *enterdir = ft.m_exitdir;
			return PBSTileInfo(ft.m_new_tile, ft.m_old_td, false);
		}

		tile = ft.m_new_tile;
		cur_td = FindFirstTrackdir(ft.m_new_td_bits);

		if (IsSafeWaitingPosition(v, tile, cur_td, true, _settings_game.pf.forbid_90_deg)) {
			bool wp_free = IsWaitingPositionFree(v, tile, cur_td, _settings_game.pf.forbid_90_deg);
			if (!(wp_free && TryReserveRailTrack(tile, TrackdirToTrack(cur_td)))) break;
			/* Safe position is all good, path valid and okay. */
			return PBSTileInfo(tile, cur_td, true);
		}

		if (!TryReserveRailTrack(tile, TrackdirToTrack(cur_td))) break;
	}

	if (ft.m_err == CFollowTrackRail::EC_OWNER || ft.m_err == CFollowTrackRail::EC_NO_WAY) {
		/* End of line, path valid and okay. */
		return PBSTileInfo(ft.m_old_tile, ft.m_old_td, true);
	}

	/* Sorry, can't reserve path, back out. */
	tile = origin.tile;
	cur_td = origin.trackdir;
	TileIndex stopped = ft.m_old_tile;
	Trackdir  stopped_td = ft.m_old_td;
	while (tile != stopped || cur_td != stopped_td) {
		if (!ft.Follow(tile, cur_td)) break;

		if (_settings_game.pf.forbid_90_deg) {
			ft.m_new_td_bits &= ~TrackdirCrossesTrackdirs(ft.m_old_td);
			assert(ft.m_new_td_bits != TRACKDIR_BIT_NONE);
		}
		assert(KillFirstBit(ft.m_new_td_bits) == TRACKDIR_BIT_NONE);

		tile = ft.m_new_tile;
		cur_td = FindFirstTrackdir(ft.m_new_td_bits);

		UnreserveRailTrack(tile, TrackdirToTrack(cur_td));
	}

	/* Path invalid. */
	return PBSTileInfo();
}

/**
 * Try to reserve any path to a safe tile, ignoring the vehicle's destination.
 * Safe tiles are tiles in front of a signal, depots and station tiles at end of line.
 *
 * @param v The vehicle.
 * @param tile The tile the search should start from.
 * @param td The trackdir the search should start from.
 * @param override_railtype Whether all physically compatible railtypes should be followed.
 * @return True if a path to a safe stopping tile could be reserved.
 */
static bool TryReserveSafeTrack(const Train *v, TileIndex tile, Trackdir td, bool override_tailtype)
{
	switch (_settings_game.pf.pathfinder_for_trains) {
		case VPF_NPF: return NPFTrainFindNearestSafeTile(v, tile, td, override_tailtype);
		case VPF_YAPF: return YapfTrainFindNearestSafeTile(v, tile, td, override_tailtype);

		default: NOT_REACHED();
	}
}

/** This class will save the current order of a vehicle and restore it on destruction. */
class VehicleOrderSaver {
private:
	Train          *v;
	Order          old_order;
	TileIndex      old_dest_tile;
	StationID      old_last_station_visited;
	VehicleOrderID index;
	bool           suppress_implicit_orders;

public:
	VehicleOrderSaver(Train *_v) :
		v(_v),
		old_order(_v->current_order),
		old_dest_tile(_v->dest_tile),
		old_last_station_visited(_v->last_station_visited),
		index(_v->cur_real_order_index),
		suppress_implicit_orders(HasBit(_v->gv_flags, GVF_SUPPRESS_IMPLICIT_ORDERS))
	{
	}

	~VehicleOrderSaver()
	{
		this->v->current_order = this->old_order;
		this->v->dest_tile = this->old_dest_tile;
		this->v->last_station_visited = this->old_last_station_visited;
		SB(this->v->gv_flags, GVF_SUPPRESS_IMPLICIT_ORDERS, 1, suppress_implicit_orders ? 1: 0);
	}

	/**
	 * Set the current vehicle order to the next order in the order list.
	 * @param skip_first Shall the first (i.e. active) order be skipped?
	 * @return True if a suitable next order could be found.
	 */
	bool SwitchToNextOrder(bool skip_first)
	{
		if (this->v->GetNumOrders() == 0) return false;

		if (skip_first) ++this->index;

		int depth = 0;

		do {
			/* Wrap around. */
			if (this->index >= this->v->GetNumOrders()) this->index = 0;

			Order *order = this->v->GetOrder(this->index);
			assert(order != NULL);

			switch (order->GetType()) {
				case OT_GOTO_DEPOT:
					/* Skip service in depot orders when the train doesn't need service. */
					if ((order->GetDepotOrderType() & ODTFB_SERVICE) && !this->v->NeedsServicing()) break;
					FALLTHROUGH;
				case OT_GOTO_STATION:
				case OT_GOTO_WAYPOINT:
					this->v->current_order = *order;
					return UpdateOrderDest(this->v, order, 0, true);
				case OT_CONDITIONAL: {
					VehicleOrderID next = ProcessConditionalOrder(order, this->v);
					if (next != INVALID_VEH_ORDER_ID) {
						depth++;
						this->index = next;
						/* Don't increment next, so no break here. */
						continue;
					}
					break;
				}
				default:
					break;
			}
			/* Don't increment inside the while because otherwise conditional
			 * orders can lead to an infinite loop. */
			++this->index;
			depth++;
		} while (this->index != this->v->cur_real_order_index && depth < this->v->GetNumOrders());

		return false;
	}
};

/* choose a track */
static Track ChooseTrainTrack(Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool force_res, bool *got_reservation, bool mark_stuck)
{
	Track best_track = INVALID_TRACK;
	bool do_track_reservation = _settings_game.pf.reserve_paths || force_res;
	bool changed_signal = false;

	assert((tracks & ~TRACK_BIT_MASK) == 0);

	if (got_reservation != NULL) *got_reservation = false;
	
	TrackBits origin_tracks = tracks;

	/* Don't use tracks here as the setting to forbid 90 deg turns might have been switched between reservation and now. */
	TrackBits res_tracks = (TrackBits)(GetReservedTrackbits(tile) & DiagdirReachesTracks(enterdir));
	/* Do we have a suitable reserved track? */
	if (res_tracks != TRACK_BIT_NONE) return FindFirstTrack(res_tracks);

	/* Quick return in case only one possible track is available */
	if (KillFirstBit(tracks) == TRACK_BIT_NONE) {
		Track track = FindFirstTrack(tracks);
		/* We need to check for signals only here, as a junction tile can't have signals. */
		if (track != INVALID_TRACK && HasPbsSignalOnTrackdir(tile, TrackEnterdirToTrackdir(track, enterdir))) {
			do_track_reservation = true;
			changed_signal = true;
			SetSignalStateByTrackdir(tile, TrackEnterdirToTrackdir(track, enterdir), SIGNAL_STATE_GREEN);
		} else if (!do_track_reservation) {
			return track;
		}
		best_track = track;
	}

	PBSTileInfo   res_dest(tile, INVALID_TRACKDIR, false);
	DiagDirection dest_enterdir = enterdir;
	if (do_track_reservation) {
		res_dest = ExtendTrainReservation(v, &tracks, &dest_enterdir);
		if (res_dest.tile == INVALID_TILE && !v->current_order.IsType(OT_GOTO_COUPLE)) {
			/* Reservation failed? */
			if (mark_stuck) MarkTrainAsStuck(v);
			if (changed_signal) SetSignalStateByTrackdir(tile, TrackEnterdirToTrackdir(best_track, enterdir), SIGNAL_STATE_RED);
			return FindFirstTrack(tracks);
		}
		if (res_dest.okay) {
			/* Got a valid reservation that ends at a safe target, quick exit. */
			if (got_reservation != NULL) *got_reservation = true;
			if (changed_signal) MarkTileDirtyByTile(tile);
			TryReserveRailTrack(v->tile, TrackdirToTrack(v->GetVehicleTrackdir()));
			return best_track;
		}

		/* Check if the train needs service here, so it has a chance to always find a depot.
		 * Also check if the current order is a service order so we don't reserve a path to
		 * the destination but instead to the next one if service isn't needed. */
		CheckIfTrainNeedsService(v);
		if (v->current_order.IsType(OT_DUMMY) || v->current_order.IsType(OT_CONDITIONAL) || v->current_order.IsType(OT_GOTO_DEPOT)) ProcessOrders(v);
	}

	/* Save the current train order. The destructor will restore the old order on function exit. */
	VehicleOrderSaver orders(v);

	/* If the current tile is the destination of the current order and
	 * a reservation was requested, advance to the next order.
	 * Don't advance on a depot order as depots are always safe end points
	 * for a path and no look-ahead is necessary. This also avoids a
	 * problem with depot orders not part of the order list when the
	 * order list itself is empty. */
	if (v->current_order.IsType(OT_LEAVESTATION)) {
		orders.SwitchToNextOrder(false);
	} else if (v->current_order.IsType(OT_LOADING) || (!v->current_order.IsType(OT_GOTO_DEPOT) && (
			v->current_order.IsType(OT_GOTO_STATION) ?
			IsRailStationTile(v->tile) && v->current_order.GetDestination() == GetStationIndex(v->tile) :
			v->tile == v->dest_tile))) {
		orders.SwitchToNextOrder(true);
	}
	
	if (v->current_order.IsType(OT_GOTO_COUPLE)) {
		Track path_found;
		
		path_found = DoTrainCouplePathfind(v, do_track_reservation);
		if (path_found != INVALID_TRACK && res_dest.tile == tile) {
			best_track = path_found;
		}
		
		if (path_found == INVALID_TRACK) {
			if (mark_stuck) MarkTrainAsStuck(v);
			FreeTrainTrackReservation(v);
			if (changed_signal) SetSignalStateByTrackdir(tile, TrackEnterdirToTrackdir(best_track, enterdir), SIGNAL_STATE_RED);
			return FindFirstTrack(origin_tracks);
		}
		if (got_reservation != NULL) *got_reservation = true;
		/*if (!res_dest.okay) {
			if (mark_stuck) MarkTrainAsStuck(v);
			FreeTrainTrackReservation(v);
		}*/
		return best_track;
	}

	if (res_dest.tile != INVALID_TILE && !res_dest.okay) {
		/* Pathfinders are able to tell that route was only 'guessed'. */
		bool      path_found = true;
		TileIndex new_tile = res_dest.tile;

		Track next_track = DoTrainPathfind(v, new_tile, dest_enterdir, tracks, path_found, do_track_reservation, &res_dest);
		if (new_tile == tile) best_track = next_track;
		v->HandlePathfindingResult(path_found);
	}

	/* No track reservation requested -> finished. */
	if (!do_track_reservation) return best_track;

	/* A path was found, but could not be reserved. */
	if (res_dest.tile != INVALID_TILE && !res_dest.okay) {
		if (mark_stuck) MarkTrainAsStuck(v);
		FreeTrainTrackReservation(v);
		return best_track;
	}

	/* No possible reservation target found, we are probably lost. */
	if (res_dest.tile == INVALID_TILE) {
		/* Try to find any safe destination. */
		PBSTileInfo origin = FollowTrainReservation(v);
		if (TryReserveSafeTrack(v, origin.tile, origin.trackdir, false)) {
			TrackBits res = GetReservedTrackbits(tile) & DiagdirReachesTracks(enterdir);
			best_track = FindFirstTrack(res);
			TryReserveRailTrack(v->tile, TrackdirToTrack(v->GetVehicleTrackdir()));
			if (got_reservation != NULL) *got_reservation = true;
			if (changed_signal) MarkTileDirtyByTile(tile);
		} else {
			FreeTrainTrackReservation(v);
			if (mark_stuck) MarkTrainAsStuck(v);
		}
		return best_track;
	}

	if (got_reservation != NULL) *got_reservation = true;

	/* Reservation target found and free, check if it is safe. */
	while (!IsSafeWaitingPosition(v, res_dest.tile, res_dest.trackdir, true, _settings_game.pf.forbid_90_deg)) {
		/* Extend reservation until we have found a safe position. */
		DiagDirection exitdir = TrackdirToExitdir(res_dest.trackdir);
		TileIndex     next_tile = TileAddByDiagDir(res_dest.tile, exitdir);
		TrackBits     reachable = TrackdirBitsToTrackBits((TrackdirBits)(GetTileTrackStatus(next_tile, TRANSPORT_RAIL, 0))) & DiagdirReachesTracks(exitdir);
		if (_settings_game.pf.forbid_90_deg) {
			reachable &= ~TrackCrossesTracks(TrackdirToTrack(res_dest.trackdir));
		}

		/* Get next order with destination. */
		if (orders.SwitchToNextOrder(true)) {
			PBSTileInfo cur_dest;
			bool path_found;
			DoTrainPathfind(v, next_tile, exitdir, reachable, path_found, true, &cur_dest);
			if (cur_dest.tile != INVALID_TILE) {
				res_dest = cur_dest;
				if (res_dest.okay) continue;
				/* Path found, but could not be reserved. */
				FreeTrainTrackReservation(v);
				if (mark_stuck) MarkTrainAsStuck(v);
				if (got_reservation != NULL) *got_reservation = false;
				changed_signal = false;
				break;
			}
		}
		/* No order or no safe position found, try any position. */
		if (!TryReserveSafeTrack(v, res_dest.tile, res_dest.trackdir, true)) {
			FreeTrainTrackReservation(v);
			if (mark_stuck) MarkTrainAsStuck(v);
			if (got_reservation != NULL) *got_reservation = false;
			changed_signal = false;
		}
		break;
	}

	TryReserveRailTrack(v->tile, TrackdirToTrack(v->GetVehicleTrackdir()));

	if (changed_signal) MarkTileDirtyByTile(tile);

	return best_track;
}

/**
 * Try to reserve a path to a safe position.
 *
 * @param v The vehicle
 * @param mark_as_stuck Should the train be marked as stuck on a failed reservation?
 * @param first_tile_okay True if no path should be reserved if the current tile is a safe position.
 * @return True if a path could be reserved.
 */
bool TryPathReserve(Train *v, bool mark_as_stuck, bool first_tile_okay)
{
	assert(v->IsPrimaryVehicle());

	/* We have to handle depots specially as the track follower won't look
	 * at the depot tile itself but starts from the next tile. If we are still
	 * inside the depot, a depot reservation can never be ours. */
	if (v->track == TRACK_BIT_DEPOT) {
		if (HasDepotReservation(v->tile)) {
			if (mark_as_stuck) MarkTrainAsStuck(v);
			return false;
		} else {
			/* Depot not reserved, but the next tile might be. */
			TileIndex next_tile = TileAddByDiagDir(v->tile, GetRailDepotDirection(v->tile));
			if (HasReservedTracks(next_tile, DiagdirReachesTracks(GetRailDepotDirection(v->tile)))) return false;
		}
	}

	Vehicle *other_train = NULL;
	PBSTileInfo origin = FollowTrainReservation(v, v->tile, v->GetVehicleTrackdir(), &other_train);
	/* The path we are driving on is already blocked by some other train.
	 * This can only happen in certain situations when mixing path and
	 * block signals or when changing tracks and/or signals.
	 * Exit here as doing any further reservations will probably just
	 * make matters worse. */
	if (other_train != NULL && other_train->index != v->index && other_train->tile != v->tile) {
		/* If we are both at the station, we prob just decoupled and we can continue */
		if (!IsRailStationTile(v->tile) || !IsRailStationTile(other_train->tile)) {
			if (mark_as_stuck) MarkTrainAsStuck(v);
			return false;
		}
	}
	/* If we have a reserved path and the path ends at a safe tile, we are finished already. */
	if (origin.okay && (v->tile != origin.tile || first_tile_okay)) {
		/* Can't be stuck then. */
		if (HasBit(v->flags, VRF_TRAIN_STUCK)) SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
		ClrBit(v->flags, VRF_TRAIN_STUCK);
		return true;
	}

	/* If we are in a depot, tentatively reserve the depot. */
	if (v->track == TRACK_BIT_DEPOT) {
		SetDepotReservation(v->tile, true);
		if (_settings_client.gui.show_track_reservation) MarkTileDirtyByTile(v->tile);
	}

	DiagDirection exitdir = TrackdirToExitdir(origin.trackdir);
	TileIndex     new_tile = TileAddByDiagDir(origin.tile, exitdir);
	TrackBits     reachable = TrackdirBitsToTrackBits(TrackStatusToTrackdirBits(GetTileTrackStatus(new_tile, TRANSPORT_RAIL, 0)) & DiagdirReachesTrackdirs(exitdir));

	if (_settings_game.pf.forbid_90_deg) reachable &= ~TrackCrossesTracks(TrackdirToTrack(origin.trackdir));

	bool res_made = false;
	ChooseTrainTrack(v, new_tile, exitdir, reachable, true, &res_made, mark_as_stuck);

	if (!res_made) {
		/* Free the depot reservation as well. */
		if (v->track == TRACK_BIT_DEPOT) SetDepotReservation(v->tile, false);
		return false;
	}

	if (HasBit(v->flags, VRF_TRAIN_STUCK)) {
		v->wait_counter = 0;
		SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
	}
	ClrBit(v->flags, VRF_TRAIN_STUCK);
	return true;
}


static bool CheckReverseTrain(const Train *v)
{
	if (_settings_game.difficulty.line_reverse_mode != 0 ||
			v->track == TRACK_BIT_DEPOT) {
		return false;
	}


	assert(v->track != TRACK_BIT_NONE);

	switch (_settings_game.pf.pathfinder_for_trains) {
		case VPF_NPF: return NPFTrainCheckReverse(v);
		case VPF_YAPF: return YapfTrainCheckReverse(v);

		default: NOT_REACHED();
	}
}

/**
 * Get the location of the next station to visit.
 * @param station Next station to visit.
 * @return Location of the new station.
 */
TileIndex Train::GetOrderStationLocation(StationID station)
{
	if (station == this->last_station_visited) this->last_station_visited = INVALID_STATION;

	const Station *st = Station::Get(station);
	if (!(st->facilities & FACIL_TRAIN)) {
		/* The destination station has no trainstation tiles. */
		this->IncrementRealOrderIndex();
		return 0;
	}

	return st->xy;
}

/** Goods at the consist have changed, update the graphics, cargo, and acceleration. */
void Train::MarkDirty()
{
	Train *v = this;
	do {
		v->colourmap = PAL_NONE;
		v->UpdateViewport(true, false);
	} while ((v = v->Next()) != NULL);

	/* need to update acceleration and cached values since the goods on the train changed. */
	this->CargoChanged();
	this->UpdateAcceleration();
}

/**
 * This function looks at the vehicle and updates its speed (cur_speed
 * and subspeed) variables. Furthermore, it returns the distance that
 * the train can drive this tick. #Vehicle::GetAdvanceDistance() determines
 * the distance to drive before moving a step on the map.
 * @return distance to drive.
 */
int Train::UpdateSpeed()
{
	switch (_settings_game.vehicle.train_acceleration_model) {
		default: NOT_REACHED();
		case AM_ORIGINAL:
			return this->DoUpdateSpeed(this->acceleration * (this->GetAccelerationStatus() == AS_BRAKE ? -4 : 2), 0, this->GetCurrentMaxSpeed());

		case AM_REALISTIC:
			int min_speed = this->GetAccelerationStatus() == AS_BRAKE ? 0 : 2;
			if (this->IsFrontWagon()) {
				min_speed = 0;
			}
			return this->DoUpdateSpeed(this->GetAcceleration(), min_speed, this->GetCurrentMaxSpeed());
	}
}

/* ===== Shunting yard ("Rozřadit") ===== */

/** A piece of a train that is one wagon group (or vehicles in no group). */
struct TrainSegment {
	Train *first;  ///< First vehicle of the segment (in chain order).
	Train *last;   ///< Last vehicle of the segment (in chain order).
	Train *anchor; ///< Anchor of the wagon group, NULL for vehicles not in a group.
};

/**
 * Split a train (logically) into its wagon groups.
 * @param v Front of the train.
 * @param segments Gets the segments in chain order.
 */
static void GetTrainSegments(Train *v, std::vector<TrainSegment> &segments)
{
	segments.clear();
	TrainSegment seg;
	seg.first = v;
	seg.anchor = GroupAnchor(v);
	for (Train *u = v; u != NULL; u = u->Next()) {
		Train *next = u->Next();
		/* Never split inside an articulated vehicle. */
		if (next == NULL || (!next->IsArticulatedPart() && GroupAnchor(next) != seg.anchor)) {
			seg.last = u;
			segments.push_back(seg);
			if (next != NULL) {
				seg.first = next;
				seg.anchor = GroupAnchor(next);
			}
		}
	}
}

/** Is there any station in a list of (saved) orders, i.e. more than a bare 'wait for couple'? */
static bool SavedOrdersHaveStation(const Order *first)
{
	for (const Order *o = first; o != NULL; o = o->next) {
		if (o->IsType(OT_GOTO_STATION)) return true;
	}
	return false;
}

/* ===== Conversion of games saved before wagon groups (savegame version 202) =====
 * Before, the own orders of a coupled part were kept ("drawer") on the vehicle
 * where it was coupled, pointing to the vehicle it was coupled to; these are
 * the same fields that now hold the hard orders and the group anchor. */

/** The vehicle of the unit of \a x whose old saved orders point at the unit of \a other, or NULL. */
static Train *LegacyDrawerTowards(const Train *x, const Train *other)
{
	for (Train *u = UnitHead(x); u != NULL; u = u->Next()) {
		if (u->hard_orders != NULL && UnitHas(other, u->group_anchor)) return u;
		if (u->Next() == NULL || !u->Next()->IsArticulatedPart()) break;
	}
	return NULL;
}

/** Old coupling point between two neighbouring vehicles? */
static bool LegacyCouplingPoint(const Train *a, const Train *b)
{
	if (b->IsArticulatedPart()) return false;
	return LegacyDrawerTowards(b, a) != NULL || LegacyDrawerTowards(a, b) != NULL;
}

/** An old wagon group and where its saved orders were. */
struct LegacySegment {
	Train *first;
	Train *last;
	Train *drawer;
	bool engine;
};

/** Split a train into its old wagon groups (as sigiex 1.6.15 did). */
static void LegacySegments(Train *v, std::vector<LegacySegment> &segments)
{
	segments.clear();
	LegacySegment seg;
	seg.first = v;
	for (Train *u = v; u != NULL; u = u->Next()) {
		Train *next = u->Next();
		if (next == NULL || LegacyCouplingPoint(u, next)) {
			seg.last = u;
			segments.push_back(seg);
			if (next != NULL) seg.first = next;
		}
	}
	for (size_t i = 0; i < segments.size(); i++) {
		LegacySegment &s = segments[i];
		s.engine = false;
		for (const Train *u = s.first; ; u = u->Next()) {
			if (u->IsEngine()) s.engine = true;
			if (u == s.last) break;
		}
		Train *back = (i > 0) ? LegacyDrawerTowards(s.first, segments[i - 1].last) : NULL;
		Train *fwd = (i + 1 < segments.size()) ? LegacyDrawerTowards(s.last, segments[i + 1].first) : NULL;
		s.drawer = back != NULL ? back : fwd;
		if (!s.engine && back != NULL && fwd != NULL && fwd != back && SavedOrdersHaveStation(fwd->hard_orders)) s.drawer = fwd;
	}
}

/** A wagon group to be made when converting an old game. */
struct LegacyNewGroup {
	Train *first;         ///< First vehicle of the group; becomes its anchor.
	Train *last;          ///< Last vehicle of the group.
	const Train *soft;    ///< Take the orders of this train, or NULL.
	Order *orders;        ///< Else these (copied) saved orders.
	VehicleID share;
	VehicleOrderID real;
	VehicleOrderID impl;
	GroupID group;
};

/** Copy a list of saved orders; NULL if not possible. */
static Order *CopySavedOrders(const Order *from)
{
	int num = 0;
	for (const Order *o = from; o != NULL; o = o->next) num++;
	if (num == 0 || !Order::CanAllocateItem(num)) return NULL;
	Order *first = NULL;
	Order *last = NULL;
	for (const Order *o = from; o != NULL; o = o->next) {
		Order *copy = new Order();
		copy->AssignOrder(*o);
		copy->next = NULL;
		if (last == NULL) first = copy; else last->next = copy;
		last = copy;
	}
	return first;
}

/**
 * Make wagon groups from the saved own orders of coupled parts of a game
 * saved before version 202. The part with the locomotive (or a train on its
 * own) gets the orders of the train; a coupled part gets its saved orders.
 * Wagons that had no saved orders of their own are not in a group.
 */
void ConvertCoupledOrdersToGroups()
{
	std::vector<LegacyNewGroup> groups;
	Train *v;
	FOR_ALL_TRAINS(v) {
		if (v->Previous() != NULL) continue;
		std::vector<LegacySegment> segments;
		LegacySegments(v, segments);
		bool has_soft = v->IsPrimaryVehicle() && v->GetNumOrders() > 0;
		bool soft_used = false;
		int first_loose = -1;
		int first_loose_engine = -1;
		for (size_t i = 0; i < segments.size(); i++) {
			const LegacySegment &s = segments[i];
			LegacyNewGroup g;
			g.first = s.first;
			g.last = s.last;
			g.soft = NULL;
			g.orders = NULL;
			const Train *d = s.drawer;
			bool use_drawer = d != NULL && d->hard_orders != NULL;
			/* The front part runs on the orders of the train, unless it was the
			 * waiting part when coupling: then its own route is saved at its
			 * other end, and the train runs on the orders of the coupling one. */
			if (i == 0 && (!use_drawer || !SavedOrdersHaveStation(d->hard_orders))) use_drawer = false;
			if (use_drawer) {
				g.orders = CopySavedOrders(d->hard_orders);
				if (g.orders == NULL) continue;
				g.share = d->hard_share_with;
				g.real = d->hard_real_index;
				g.impl = d->hard_impl_index;
				g.group = d->hard_group;
			} else if (i == 0 && has_soft) {
				g.soft = v;
				soft_used = true;
			} else {
				if (first_loose < 0) first_loose = (int)i;
				if (first_loose_engine < 0 && s.engine) first_loose_engine = (int)i;
				continue;
			}
			groups.push_back(g);
		}
		/* Orders of the train not used by its front part: they belong to the part
		 * that coupled it (with a locomotive), or else to wagons without saved orders. */
		if (first_loose_engine >= 0) first_loose = first_loose_engine;
		if (has_soft && !soft_used && first_loose >= 0) {
			LegacyNewGroup g;
			g.first = segments[first_loose].first;
			g.last = segments[first_loose].last;
			g.soft = v;
			g.orders = NULL;
			groups.push_back(g);
		}
	}

	/* Forget the old saved orders and markers. */
	FOR_ALL_TRAINS(v) {
		v->ClearHardOrders();
		v->group_anchor = INVALID_VEHICLE;
	}

	for (size_t i = 0; i < groups.size(); i++) {
		LegacyNewGroup &g = groups[i];
		Train *a = g.first;
		if (g.soft != NULL) {
			if (!SetHardOrdersFromTrain(a, g.soft, true)) continue;
		} else {
			a->hard_orders = g.orders;
			a->group_anchor = a->index;
			a->hard_share_with = g.share;
			a->hard_real_index = g.real;
			a->hard_impl_index = g.impl;
			a->hard_group = g.group;
		}
		for (Train *u = g.first; ; u = u->Next()) {
			u->group_anchor = a->index;
			if (u == g.last) break;
		}
	}
}

/**
 * Find a train depot right next to a station, to be used as the store of a shunting yard.
 * @param st The station.
 * @param v The train (owner and rail type).
 * @return The depot tile, or INVALID_TILE.
 */
static TileIndex FindYardDepot(const Station *st, const Train *v)
{
	TILE_AREA_LOOP(tile, st->train_station) {
		if (!IsRailStationTile(tile) || GetStationIndex(tile) != st->index) continue;
		for (DiagDirection dir = DIAGDIR_BEGIN; dir < DIAGDIR_END; dir++) {
			TileIndex t = TileAddByDiagDir(tile, dir);
			if (!IsValidTile(t) || !IsRailDepotTile(t)) continue;
			if (GetTileOwner(t) != v->owner) continue;
			if (!HasBit(v->compatible_railtypes, GetRailType(t))) continue;
			return t;
		}
	}
	return INVALID_TILE;
}

/**
 * A train of wagons just cloned in a depot (free wagons): make it a stopped
 * train of its own, like a decoupled wagon group. Its orders are cloned after.
 * @param f First wagon.
 */
void MakeClonedWagonTrain(Train *f)
{
	/* Built as free wagons: it is a train now, not free wagons any more. */
	f->ClearFreeWagon();
	f->SetFrontWagon();
	f->vehstatus |= VS_STOPPED;
	f->current_order.Free();
	SetTrainGroupID(f, DEFAULT_GROUP);
	NormaliseTrainHead(f, CCF_ARRANGE);
	GroupStatistics::CountVehicle(f, 1);
	InvalidateWindowData(WC_VEHICLE_DEPOT, f->tile);
	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
}

/**
 * Put a wagon group, already cut off from its train, into the yard depot
 * as a stopped train with its own orders, waiting for coupling.
 * @param seg The group.
 * @param depot The depot tile.
 */
static void StoreGroupInDepot(TrainSegment &seg, TileIndex depot)
{
	Train *f = seg.first;
	if (f->IsEngine()) {
		f->SetFrontEngine();
	} else {
		f->SetFrontWagon();
	}

	DiagDirection dir = GetRailDepotDirection(depot);
	int x = TileX(depot) * TILE_SIZE | _vehicle_initial_x_fract[dir];
	int y = TileY(depot) * TILE_SIZE | _vehicle_initial_y_fract[dir];
	for (Train *u = f; u != NULL; u = u->Next()) {
		u->tile = depot;
		u->x_pos = x;
		u->y_pos = y;
		u->z_pos = GetSlopePixelZ(x, y);
		u->direction = DiagDirToDir(dir);
		u->track = TRACK_BIT_DEPOT;
		u->vehstatus |= VS_HIDDEN;
		u->cur_speed = 0;
		ClrBit(u->gv_flags, GVF_GOINGUP_BIT);
		ClrBit(u->gv_flags, GVF_GOINGDOWN_BIT);
		u->UpdatePosition();
		u->UpdateViewport(true, false);
	}
	f->vehstatus |= VS_STOPPED;
	f->current_order.Free();

	SetTrainGroupID(f, DEFAULT_GROUP);
	NormaliseTrainHead(f, CCF_ARRANGE);
	GroupStatistics::CountVehicle(f, 1);

	if (seg.anchor != NULL) RestoreHardOrders(f, seg.anchor, false);
	if (f->GetNumOrders() == 0) {
		/* No own orders saved: it just waits here. */
		DeleteVehicleOrders(f, false, true);
		CreateWaitForCoupleOrder(f);
		f->cur_real_order_index = f->cur_implicit_order_index = 0;
	}
	f->current_order.AssignOrder(*f->GetOrder(f->cur_real_order_index));
	f->dest_tile = 0;

	InvalidateWindowData(WC_VEHICLE_DEPOT, depot);
	SetWindowDirty(WC_VEHICLE_VIEW, f->index);
}

/**
 * A wagon group waiting in a yard depot with only 'wait for couple' (its route
 * was lost in older versions) gets its route back from saved orders it still carries.
 * @param g Front of the group.
 */
static void RepairWaitingGroup(Train *g)
{
	if (g->orders.list != NULL && SavedOrdersHaveStation(g->GetFirstOrder())) return;
	Train *a = GroupAnchor(g);
	if (a == NULL || !SavedOrdersHaveStation(a->hard_orders)) return;
	if (!RestoreHardOrders(g, a, false)) return;
	g->current_order.AssignOrder(*g->GetOrder(g->cur_real_order_index));
	SetWindowDirty(WC_VEHICLE_VIEW, g->index);
}

/**
 * The cargo filter of the sort order of a train standing in a shunting yard.
 * @param v Front of the train.
 * @return The cargo wagon groups must carry to be taken along, or CT_INVALID for any cargo.
 */
static CargoID YardCargoFilter(const Train *v)
{
	const Order *o = v->GetOrder(v->cur_real_order_index + 1);
	if (o == NULL || !o->IsType(OT_DECOUPLE) || !o->GetDecoupleSort() || !o->HasCoupleCargoType()) return CT_INVALID;
	return o->GetCoupleCargoType();
}

/**
 * Does a part of a train carry a cargo type (at least one of its vehicles)?
 * @param first First vehicle of the part.
 * @param last Last vehicle of the part, NULL for up to the end of the train.
 * @param cargo The cargo type, CT_INVALID for any cargo (always true).
 */
static bool PartCarriesCargo(const Train *first, const Train *last, CargoID cargo)
{
	if (cargo == CT_INVALID) return true;
	for (const Train *u = first; u != NULL; u = u->Next()) {
		if (u->cargo_cap > 0 && u->cargo_type == cargo) return true;
		if (u == last) break;
	}
	return false;
}

/**
 * The next station of a wagon group waiting in a yard depot.
 * @param g Front of the group.
 * @param yard The yard station (not counted).
 */
static StationID WaitingGroupDestination(const Train *g, StationID yard)
{
	if (g->GetNumOrders() == 0) return INVALID_STATION;
	return NextStationInOrders(g, g->cur_real_order_index + 1, yard);
}

/**
 * A wagon group reached a shunting yard: when the yard is the next station in
 * its own orders, that is now the last place reached.
 * @param first First of the saved orders.
 * @param index Saved position (last place reached); updated.
 * @param yard The yard station.
 */
static void AdvanceSavedPosition(const Order *first, VehicleOrderID &index, StationID yard)
{
	int num = 0;
	for (const Order *o = first; o != NULL; o = o->next) num++;
	for (int i = 1; i <= num; i++) {
		int at = (index + i) % num;
		const Order *o = first;
		for (int j = 0; j < at; j++) o = o->next;
		/* 'Wait for decouple': the own orders do not go on past it while coupled. */
		if (o->IsType(OT_WAIT_DECOUPLE)) return;
		if (!o->IsType(OT_GOTO_STATION)) continue;
		if (o->GetDestination() == yard) index = at;
		return; // only the very next station counts
	}
}

/**
 * A train leaves a station: every wagon group of it, for which this station
 * is the next one in its own orders, has now reached it. (Shunting yards
 * already did this on arrival.)
 * @param v Front of the train.
 * @param station The station being left.
 */
void AdvanceCoupledGroupsAtStation(Train *v, StationID station)
{
	if (station == INVALID_STATION) return;
	for (Train *u = v; u != NULL; u = u->Next()) {
		if (u->hard_orders == NULL || u->group_anchor != u->index) continue;
		AdvanceSavedPosition(u->hard_orders, u->hard_real_index, station);
		u->hard_impl_index = u->hard_real_index;
	}
}

/**
 * Same as #AdvanceSavedPosition for a group waiting in a yard depot (its real orders).
 * @param g Front of the group.
 * @param yard The yard station.
 */
static void AdvanceGroupPosition(Train *g, StationID yard)
{
	if (g->orders.list == NULL) return;
	VehicleOrderID index = g->cur_real_order_index;
	AdvanceSavedPosition(g->GetFirstOrder(), index, yard);
	g->cur_real_order_index = g->cur_implicit_order_index = index;
}

/**
 * Take a waiting wagon group out of the yard depot and couple it behind a train.
 * The positions are set afterwards by #LayOutTrainInPlatform.
 * @param v Front of the train.
 * @param g Front of the group (stopped in the depot).
 */
static void TakeGroupFromDepot(Train *v, Train *g)
{
	TileIndex depot = g->tile;
	Train *last = v->Last();

	DeleteWindowById(WC_VEHICLE_VIEW, g->index);
	DeleteWindowById(WC_VEHICLE_ORDERS, g->index);
	DeleteWindowById(WC_VEHICLE_REFIT, g->index);
	DeleteWindowById(WC_VEHICLE_DETAILS, g->index);
	DeleteWindowById(WC_VEHICLE_TIMETABLE, g->index);
	DeleteNewGRFInspectWindow(GSF_TRAINS, g->index);

	/* Its group keeps its own orders and where it is in them, just like with normal coupling. */
	PrepareGroupsForCouple(g);

	DeleteVehicleOrders(g);
	RemoveVehicleFromGroup(g);
	g->unitnumber = 0;
	GroupStatistics::CountVehicle(g, -1);

	v->profit_this_year += g->profit_this_year;
	v->profit_last_year += g->profit_last_year;
	g->profit_this_year = 0;
	g->profit_last_year = 0;

	g->vehstatus &= ~VS_STOPPED;
	g->current_order.Free();
	g->ClearFrontWagon();
	g->ClearFrontEngine();

	last->SetNext(g);
	InvalidateWindowData(WC_VEHICLE_DEPOT, depot);
}

/**
 * Information about the platform behind the front of a train.
 */
struct PlatformLine {
	int axis_x;    ///< 1 if the platform runs along X, 0 if along Y.
	int back;      ///< Direction pointing to the back of the train along the axis (+1 or -1).
	int limit;     ///< Coordinate (x or y) of the back end of the platform.
};

/**
 * Determine the platform behind the front of a train standing in a station.
 * @param v Front of the train.
 * @param st The station.
 * @param line Gets the platform information.
 * @return false if the train is not standing straight in the platform.
 */
static bool GetPlatformLine(const Train *v, StationID st, PlatformLine &line)
{
	if (!IsRailStationTile(v->tile) || GetStationIndex(v->tile) != st) return false;
	if (v->track != TRACK_BIT_X && v->track != TRACK_BIT_Y) return false;

	DiagDirection back_dir = ReverseDiagDir(DirToDiagDir(v->direction));
	Axis axis = GetRailStationAxis(v->tile);
	if (DiagDirToAxis(back_dir) != axis) return false;

	TileIndex end = v->tile;
	for (;;) {
		TileIndex next = TileAddByDiagDir(end, back_dir);
		if (!IsValidTile(next) || !IsRailStationTile(next) || GetStationIndex(next) != st || GetRailStationAxis(next) != axis) break;
		end = next;
	}

	TileIndexDiffC diff = TileIndexDiffCByDiagDir(back_dir);
	line.axis_x = (axis == AXIS_X) ? 1 : 0;
	line.back = line.axis_x ? diff.x : diff.y;
	int tile_coord = (line.axis_x ? TileX(end) : TileY(end)) * TILE_SIZE;
	line.limit = (line.back > 0) ? tile_coord + TILE_SIZE - 1 : tile_coord;
	return true;
}

/**
 * Coordinate of the back end of a chain of vehicles laid out from the front along a platform.
 * @param v Front vehicle (its position is kept).
 * @param line The platform.
 * @param extra Vehicles to add after the last one (may be NULL).
 */
static int TrainBackCoordinate(const Train *v, const PlatformLine &line, const Train *extra)
{
	int c = line.axis_x ? v->x_pos : v->y_pos;
	const Train *u = v;
	for (; u->Next() != NULL; u = u->Next()) c += line.back * u->CalcNextVehicleOffset();
	if (extra != NULL) {
		/* Distance to the first added vehicle and along the added group: both
		 * halves rounded up, which is exact for even lengths and at most one
		 * unit too much per joint for odd ones (the added vehicles may be turned). */
		c += line.back * ((u->gcache.cached_veh_length + 1) / 2 + (extra->gcache.cached_veh_length + 1) / 2);
		u = extra;
		for (; u->Next() != NULL; u = u->Next()) c += line.back * ((u->gcache.cached_veh_length + 1) / 2 + (u->Next()->gcache.cached_veh_length + 1) / 2);
	}
	c += line.back * ((u->gcache.cached_veh_length + 1) / 2);
	return c;
}

/**
 * Move the front of a train to the front end of the platform it faces,
 * so as much of the platform as possible is behind it.
 * @param v Front of the train (only this vehicle is moved; lay out the rest afterwards).
 * @param st The station.
 */
static void MoveFrontToPlatformEnd(Train *v, StationID st)
{
	DiagDirection front_dir = DirToDiagDir(v->direction);
	Axis axis = GetRailStationAxis(v->tile);
	TileIndex end = v->tile;
	for (;;) {
		TileIndex next = TileAddByDiagDir(end, front_dir);
		if (!IsValidTile(next) || !IsRailStationTile(next) || GetStationIndex(next) != st || GetRailStationAxis(next) != axis) break;
		end = next;
	}
	TileIndexDiffC diff = TileIndexDiffCByDiagDir(front_dir);
	bool along_x = (axis == AXIS_X);
	int f = along_x ? diff.x : diff.y;
	int tile_coord = (along_x ? TileX(end) : TileY(end)) * TILE_SIZE;
	int front_limit = (f > 0) ? tile_coord + TILE_SIZE - 1 : tile_coord;
	int c = front_limit - f * ((v->gcache.cached_veh_length + 1) / 2);
	if (along_x) {
		v->x_pos = c;
	} else {
		v->y_pos = c;
	}
	v->tile = TileVirtXY(v->x_pos, v->y_pos);
	v->UpdatePosition();
	v->UpdateViewport(true, true);
}

/** Does a coordinate lie inside the platform (not beyond its back end)? */
static inline bool InsidePlatform(int c, const PlatformLine &line)
{
	return line.back > 0 ? c <= line.limit : c >= line.limit;
}

/**
 * Put all vehicles of a train behind its front in a straight line along the platform.
 * @param v Front of the train.
 * @param line The platform.
 */
static void LayOutTrainInPlatform(Train *v, const PlatformLine &line)
{
	int c = line.axis_x ? v->x_pos : v->y_pos;
	for (Train *u = v; u->Next() != NULL; u = u->Next()) {
		Train *w = u->Next();
		c += line.back * u->CalcNextVehicleOffset();
		w->x_pos = line.axis_x ? c : v->x_pos;
		w->y_pos = line.axis_x ? v->y_pos : c;
		w->z_pos = v->z_pos;
		w->tile = TileVirtXY(w->x_pos, w->y_pos);
		w->direction = v->direction;
		w->track = v->track;
		w->vehstatus &= ~VS_HIDDEN;
		ClrBit(w->gv_flags, GVF_GOINGUP_BIT);
		ClrBit(w->gv_flags, GVF_GOINGDOWN_BIT);
		w->UpdatePosition();
		w->UpdateViewport(true, true);
	}
}

/**
 * Sort a train in a shunting yard: wagon groups that do not go to the next
 * station of the locomotive are stored in the depot next to the station, and
 * groups waiting there for that station are added, as far as the platform allows.
 * @param v Front of the train, stopped in the yard station.
 * @param station The yard station.
 * @return Front of the train afterwards.
 */
static Train *SortTrainInYard(Train *v, StationID station)
{
	const Station *st = Station::Get(station);
	TileIndex depot = FindYardDepot(st, v);
	if (depot == INVALID_TILE) {
		if (v->owner == _local_company) {
			/* Is there a depot of ours, just with a track type the locomotive can't use? */
			bool wrong_type = false;
			TILE_AREA_LOOP(tile, st->train_station) {
				if (!IsRailStationTile(tile) || GetStationIndex(tile) != st->index) continue;
				for (DiagDirection dir = DIAGDIR_BEGIN; dir < DIAGDIR_END; dir++) {
					TileIndex t = TileAddByDiagDir(tile, dir);
					if (IsValidTile(t) && IsRailDepotTile(t) && GetTileOwner(t) == v->owner) wrong_type = true;
				}
			}
			SetDParam(0, v->index);
			AddVehicleAdviceNewsItem(wrong_type ? STR_NEWS_SORT_DEPOT_WRONG_RAILTYPE : STR_NEWS_SORT_NO_DEPOT, v->index);
		}
		return v;
	}

	PlatformLine line;
	if (!IsRailStationTile(v->Last()->tile) || GetStationIndex(v->Last()->tile) != station || !GetPlatformLine(v, station, line)) {
		if (v->owner == _local_company) {
			SetDParam(0, v->index);
			AddVehicleAdviceNewsItem(STR_NEWS_SORT_NOT_IN_PLATFORM, v->index);
		}
		return v;
	}

	/* Where does the locomotive go next? */
	StationID loco_dest = NextStationInOrders(v, v->cur_real_order_index + 1, station);

	std::vector<TrainSegment> segments;
	GetTrainSegments(v, segments);

	/* The part with the locomotive must be the front; it stays. */
	size_t main = 0;
	for (size_t i = 0; i < segments.size(); i++) {
		bool engine = false;
		for (Train *u = segments[i].first; ; u = u->Next()) {
			if (u->IsEngine()) engine = true;
			if (u == segments[i].last) break;
		}
		if (engine) {
			main = i;
			break;
		}
	}
	if (main != 0) {
		/* Pushed train: groups in front of the locomotive. Not supported. */
		if (v->owner == _local_company) {
			SetDParam(0, v->index);
			AddVehicleAdviceNewsItem(STR_NEWS_SORT_NOT_IN_PLATFORM, v->index);
		}
		return v;
	}

	/* Decide which groups stay and cut the train apart. */
	CargoID cargo_filter = YardCargoFilter(v);
	std::vector<bool> keep(segments.size(), true);
	for (size_t i = 1; i < segments.size(); i++) {
		if (segments[i].anchor == NULL) continue; // not in a group: stays with the train
		Train *d = segments[i].anchor;
		/* The group has reached this yard: move on in its own orders. */
		AdvanceSavedPosition(d->hard_orders, d->hard_real_index, station);
		d->hard_impl_index = d->hard_real_index;
		/* The saved position is the last place reached: look from the order after it. */
		StationID dest = NextStationInSavedOrders(d->hard_orders, d->hard_real_index + 1, station);
		keep[i] = (loco_dest != INVALID_STATION && dest == loco_dest) && PartCarriesCargo(segments[i].first, segments[i].last, cargo_filter);
	}

	/* Maximum length set in the order: leave groups (from the back) in the
	 * yard while the train would be longer. Unknown wagons always stay. */
	const Order *yard_order = v->GetOrder(v->cur_real_order_index + 1);
	uint max_units = (yard_order != NULL && yard_order->IsType(OT_DECOUPLE) && yard_order->GetDecoupleSort()) ? yard_order->GetNumDecouple() : 0;
	if (max_units > 0) {
		std::vector<uint> units(segments.size(), 0);
		uint total = 0;
		for (size_t i = 0; i < segments.size(); i++) {
			for (Train *u = segments[i].first; ; u = u->Next()) {
				if (!u->IsArticulatedPart()) units[i]++;
				if (u == segments[i].last) break;
			}
			if (keep[i]) total += units[i];
		}
		for (size_t i = segments.size() - 1; i > 0 && total > max_units; i--) {
			if (!keep[i] || segments[i].anchor == NULL) continue;
			keep[i] = false;
			total -= units[i];
		}
	}
	for (size_t i = 0; i < segments.size(); i++) segments[i].last->SetNext(NULL);

	/* Re-link the train: locomotive part + groups that stay. */
	Train *tail = segments[0].last;
	for (size_t i = 1; i < segments.size(); i++) {
		if (!keep[i]) continue;
		tail->SetNext(segments[i].first);
		tail = segments[i].last;
	}

	/* Store the others in the depot. */
	for (size_t i = 1; i < segments.size(); i++) {
		if (!keep[i]) StoreGroupInDepot(segments[i], depot);
	}
	HandOverToWaitingTrains(station, depot, v->owner);

	NormaliseTrainHead(v, CCF_ARRANGE_STATION);

	/* The rest is done in the next tick, when the train is not moving any more
	 * (this is called while the front is entering the station). */
	SetBit(v->flags, VRF_YARD_SORT_PENDING);
	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
	return v;
}

/**
 * Does the train take along any wagon group (a part that was coupled)?
 * @param v Front of the train.
 */
static bool TrainHasWagonGroups(Train *v)
{
	std::vector<TrainSegment> segments;
	GetTrainSegments(v, segments);
	for (size_t i = 1; i < segments.size(); i++) {
		if (segments[i].anchor != NULL) return true;
	}
	return false;
}

/**
 * Couple the groups waiting in a yard depot for the next station of a train,
 * oldest first, as long as the train fits the platform.
 * @param v Front of the train, standing in the yard platform.
 * @param station The yard station.
 * @param depot The yard depot.
 * @param line The platform.
 * @return true if a group was added.
 */
static bool AddWaitingGroups(Train *v, StationID station, TileIndex depot, PlatformLine &line)
{
	StationID loco_dest = NextStationInOrders(v, v->cur_real_order_index + 1, station);
	if (loco_dest == INVALID_STATION) return false;

	/* Maximum number of vehicles (units, like for decoupling) set in the order, 0: the platform decides. */
	const Order *sort_order = v->GetOrder(v->cur_real_order_index + 1);
	uint max_units = (sort_order != NULL && sort_order->IsType(OT_DECOUPLE) && sort_order->GetDecoupleSort()) ? sort_order->GetNumDecouple() : 0;
	CargoID cargo_filter = YardCargoFilter(v);

	std::vector<Train *> waiting;
	Train *t;
	FOR_ALL_TRAINS(t) {
		if (!t->IsPrimaryVehicle() || t->owner != v->owner || t->tile != depot || !t->IsStoppedInDepot()) continue;
		if (HasBit(t->flags, VRF_YARD_IN_DEPOT)) continue; // a locomotive waiting there itself
		RepairWaitingGroup(t);
		AdvanceGroupPosition(t, station);
		if (WaitingGroupDestination(t, station) != loco_dest) continue;
		if (!PartCarriesCargo(t, NULL, cargo_filter)) continue;
		waiting.push_back(t);
	}

	bool added = false;
	for (size_t i = 0; i < waiting.size(); i++) {
		if (!InsidePlatform(TrainBackCoordinate(v, line, waiting[i]), line)) continue; // does not fit: waits for the next train
		if (max_units > 0 && CountVehiclesInVehicles(v) + CountVehiclesInVehicles(waiting[i]) > max_units) continue;
		TakeGroupFromDepot(v, waiting[i]);
		NormaliseTrainHead(v, CCF_ARRANGE_STATION);
		added = true;
	}

	LayOutTrainInPlatform(v, line);
	v->ConsistChanged(CCF_ARRANGE_STATION);
	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
	SetWindowDirty(WC_VEHICLE_DETAILS, v->index);
	SetWindowDirty(WC_VEHICLE_VIEW, v->index);
	return added;
}

/**
 * Second part of sorting in a shunting yard, done when the train stands in
 * the platform: turn towards the next station, use the whole platform and
 * add the waiting groups for the locomotive's destination.
 * @param v Front of the train.
 * @return Front of the train afterwards.
 */
static Train *FinishSortTrainInYard(Train *v, bool allow_wait = true)
{
	ClrBit(v->flags, VRF_YARD_SORT_PENDING);
	StationID station = v->last_station_visited;
	if (!Station::IsValidID(station)) return v;
	const Station *st = Station::Get(station);
	TileIndex depot = FindYardDepot(st, v);
	PlatformLine line;
	if (depot == INVALID_TILE || !GetPlatformLine(v, station, line)) return v;

	StationID loco_dest = NextStationInOrders(v, v->cur_real_order_index + 1, station);

	/* Face the way the train will leave: the locomotive goes to that end
	 * ("runs around"), so the added groups are behind it. */
	if (loco_dest != INVALID_STATION) {
		Order saved_order = v->current_order;
		TileIndex saved_dest = v->dest_tile;
		v->current_order.MakeGoToStation(loco_dest);
		v->dest_tile = Station::Get(loco_dest)->xy;
		bool turn = CheckReverseTrain(v);
		v->current_order = saved_order;
		v->dest_tile = saved_dest;
		if (turn) v = ReverseTrainDirection(v, true);
	}

	/* Use the whole platform: front to its far end, the rest behind. */
	MoveFrontToPlatformEnd(v, station);
	if (!GetPlatformLine(v, station, line)) return v;
	LayOutTrainInPlatform(v, line);

	AddWaitingGroups(v, station, depot, line);

	/* Turning around reserved the way out already. Give it back while the
	 * train stands here (it is reserved again when leaving), so a waiting
	 * train does not block the station throat for the others. */
	FreeTrainTrackReservation(v);

	/* 'Wait for load': do not leave without any wagon group; wait in the
	 * yard depot so the platform is free for other trains. */
	const Order *sort_order = v->GetOrder(v->cur_real_order_index + 1);
	if (allow_wait && sort_order != NULL && sort_order->IsType(OT_DECOUPLE) && sort_order->GetDecoupleSort() && sort_order->GetDecoupleSortWait() &&
			v->current_order.IsType(OT_LOADING) && !TrainHasWagonGroups(v)) {
		EnterYardDepot(v, station, depot);
	}
	return v;
}

/**
 * Remove the reservation of the whole platform a tile belongs to.
 * @param tile A platform tile.
 */
static void UnreservePlatform(TileIndex tile)
{
	if (!IsRailStationTile(tile)) return;
	Axis axis = GetRailStationAxis(tile);
	DiagDirection back = AxisToDiagDir(axis);
	TileIndex start = tile;
	for (;;) {
		TileIndex prev = TileAddByDiagDir(start, ReverseDiagDir(back));
		if (!IsValidTile(prev) || !IsCompatibleTrainStationTile(prev, start)) break;
		start = prev;
	}
	SetRailStationPlatformReservation(start, back, false);
}

/**
 * A locomotive waiting for load goes into the yard depot (invisibly, like
 * the stored wagon groups), so it does not block a platform.
 * @param v Front of the train, loading in the yard.
 * @param station The yard station.
 * @param depot The yard depot.
 */
static void EnterYardDepot(Train *v, StationID station, TileIndex depot)
{
	if (v->current_order.IsType(OT_LOADING)) v->LeaveStation();
	ClrBit(v->flags, VRF_LEAVING_STATION);
	ClrBit(v->flags, VRF_YARD_WAITING);
	FreeTrainTrackReservation(v);

	/* Free the platform and tell the signals. */
	TileIndex old_tile = v->tile;
	Track old_track = TrackBitsToTrack(v->track);
	UnreservePlatform(v->tile);
	if (v->Last()->tile != v->tile) UnreservePlatform(v->Last()->tile);

	DiagDirection dir = GetRailDepotDirection(depot);
	int x = TileX(depot) * TILE_SIZE | _vehicle_initial_x_fract[dir];
	int y = TileY(depot) * TILE_SIZE | _vehicle_initial_y_fract[dir];
	for (Train *u = v; u != NULL; u = u->Next()) {
		u->tile = depot;
		u->x_pos = x;
		u->y_pos = y;
		u->z_pos = GetSlopePixelZ(x, y);
		u->direction = DiagDirToDir(dir);
		u->track = TRACK_BIT_DEPOT;
		u->vehstatus |= VS_HIDDEN;
		ClrBit(u->gv_flags, GVF_GOINGUP_BIT);
		ClrBit(u->gv_flags, GVF_GOINGDOWN_BIT);
		u->UpdatePosition();
		u->UpdateViewport(true, false);
	}
	v->cur_speed = 0;
	v->subspeed = 0;
	v->vehstatus |= VS_STOPPED;
	v->last_station_visited = station;
	/* Stay at the yard order. */
	const Order *order = v->GetOrder(v->cur_real_order_index);
	if (order != NULL) v->current_order.AssignOrder(*order);
	v->current_order_time = 0;
	SetBit(v->flags, VRF_YARD_IN_DEPOT);

	if (old_track != INVALID_TRACK) {
		AddTrackToSignalBuffer(old_tile, old_track, v->owner);
		UpdateSignalsInBuffer();
	}
	InvalidateWindowData(WC_VEHICLE_DEPOT, depot);
	SetWindowDirty(WC_VEHICLE_VIEW, v->index);
	SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
}

/**
 * Number of free platforms in a station: no train on them and nothing reserved.
 * @param station The station (INVALID_STATION or not a rail station: 0).
 * @return The number of free platforms.
 */
uint CountFreePlatforms(StationID station)
{
	const Station *st = Station::GetIfValid(station);
	if (st == NULL || st->train_station.tile == INVALID_TILE) return 0;
	uint count = 0;
	TILE_AREA_LOOP(tile, st->train_station) {
		if (!IsRailStationTile(tile) || GetStationIndex(tile) != station) continue;
		DiagDirection d = AxisToDiagDir(GetRailStationAxis(tile));
		TileIndex prev = TileAddByDiagDir(tile, ReverseDiagDir(d));
		if (IsValidTile(prev) && IsCompatibleTrainStationTile(prev, tile)) continue; // not the start of a platform

		bool free = true;
		for (TileIndex t = tile; IsValidTile(t) && IsCompatibleTrainStationTile(t, tile); t = TileAddByDiagDir(t, d)) {
			if (HasStationReservation(t) || HasVehicleOnPos(t, NULL, &TrainOnTileEnum)) {
				free = false;
				break;
			}
		}
		if (free) count++;
	}
	return count;
}

/**
 * Find a free platform in a station: no train on it and nothing reserved.
 * @param station The station.
 * @param length Required length in pixels.
 * @param start Gets the first tile of the platform.
 * @param dir Gets the direction from \a start along the platform.
 * @return true if one was found.
 */
static bool FindFreePlatform(StationID station, int length, TileIndex &start, DiagDirection &dir)
{
	const Station *st = Station::Get(station);
	int best = 0;
	TILE_AREA_LOOP(tile, st->train_station) {
		if (!IsRailStationTile(tile) || GetStationIndex(tile) != station) continue;
		DiagDirection d = AxisToDiagDir(GetRailStationAxis(tile));
		TileIndex prev = TileAddByDiagDir(tile, ReverseDiagDir(d));
		if (IsValidTile(prev) && IsCompatibleTrainStationTile(prev, tile)) continue; // not the start of a platform

		int tiles = 0;
		bool free = true;
		for (TileIndex t = tile; IsValidTile(t) && IsCompatibleTrainStationTile(t, tile); t = TileAddByDiagDir(t, d)) {
			if (HasStationReservation(t) || HasVehicleOnPos(t, NULL, &TrainOnTileEnum)) {
				free = false;
				break;
			}
			tiles++;
		}
		if (!free || tiles * (int)TILE_SIZE < length || tiles <= best) continue;
		best = tiles;
		start = tile;
		dir = d;
	}
	return best > 0;
}

/**
 * Put a train from the yard depot onto a free platform of the yard.
 * @param v Front of the train.
 * @param start First tile of the platform.
 * @param dir Direction along the platform; the train faces this way.
 */
static void PlaceTrainOnPlatform(Train *v, TileIndex start, DiagDirection dir)
{
	TileIndex end = start;
	for (;;) {
		TileIndex next = TileAddByDiagDir(end, dir);
		if (!IsValidTile(next) || !IsCompatibleTrainStationTile(next, start)) break;
		end = next;
	}
	Axis axis = DiagDirToAxis(dir);
	TrackBits track = AxisToTrackBits(axis);
	int x = TileX(end) * TILE_SIZE + TILE_SIZE / 2;
	int y = TileY(end) * TILE_SIZE + TILE_SIZE / 2;

	for (Train *u = v; u != NULL; u = u->Next()) {
		u->vehstatus &= ~VS_HIDDEN;
		u->track = track;
		u->direction = DiagDirToDir(dir);
		u->x_pos = x;
		u->y_pos = y;
		u->tile = end;
		u->z_pos = GetSlopePixelZ(x, y);
	}
	v->vehstatus &= ~VS_STOPPED;

	SetRailStationPlatformReservation(start, dir, true);
	AddTrackToSignalBuffer(start, AxisToTrack(axis), v->owner);
	UpdateSignalsInBuffer();
}

/**
 * A locomotive waiting in a yard depot: come out to a free platform when
 * there is load for it, when the timetabled stay time is over, or when the
 * player started it.
 * @param v Front of the train (in the yard depot).
 * @return true if it came out.
 */
static bool TryReleaseFromYardDepot(Train *v)
{
	StationID station = v->last_station_visited;
	if (!Station::IsValidID(station) || !IsRailDepotTile(v->tile)) {
		ClrBit(v->flags, VRF_YARD_IN_DEPOT);
		return false;
	}
	TileIndex depot = v->tile;

	StationID loco_dest = NextStationInOrders(v, v->cur_real_order_index + 1, station);
	const Order *sort_order = v->GetOrder(v->cur_real_order_index + 1);
	uint max_units = (sort_order != NULL && sort_order->IsType(OT_DECOUPLE) && sort_order->GetDecoupleSort()) ? sort_order->GetNumDecouple() : 0;
	bool have_load = false;
	if (loco_dest != INVALID_STATION) {
		Train *t;
		FOR_ALL_TRAINS(t) {
			if (t == v || !t->IsPrimaryVehicle() || t->owner != v->owner || t->tile != depot || !t->IsStoppedInDepot()) continue;
			if (HasBit(t->flags, VRF_YARD_IN_DEPOT)) continue;
			RepairWaitingGroup(t);
			AdvanceGroupPosition(t, station);
			if (max_units > 0 && CountVehiclesInVehicles(v) + CountVehiclesInVehicles(t) > max_units) continue;
			if (WaitingGroupDestination(t, station) == loco_dest && PartCarriesCargo(t, NULL, YardCargoFilter(v))) {
				have_load = true;
				break;
			}
		}
	}
	const Order *order = v->GetOrder(v->cur_real_order_index);
	uint max_wait = (order != NULL) ? order->GetTimetabledWait() : 0;
	bool timeout = max_wait > 0 && v->current_order_time >= max_wait;
	bool started = (v->vehstatus & VS_STOPPED) == 0;
	if (!have_load && !timeout && !started) return false;

	TileIndex start;
	DiagDirection dir;
	if (!FindFreePlatform(station, v->gcache.cached_total_length, start, dir)) {
		/* No free platform: try again later. */
		v->vehstatus |= VS_STOPPED;
		return false;
	}

	ClrBit(v->flags, VRF_YARD_IN_DEPOT);
	PlaceTrainOnPlatform(v, start, dir);
	PlatformLine line;
	if (GetPlatformLine(v, station, line)) LayOutTrainInPlatform(v, line);

	/* Stop here as if it just arrived, then pick up the load. */
	if (order != NULL) v->current_order.AssignOrder(*order);
	v->last_station_visited = station;
	v->force_proceed = TFP_NONE;
	v->BeginLoading();
	FinishSortTrainInYard(v, false);

	InvalidateWindowData(WC_VEHICLE_DEPOT, depot);
	SetWindowDirty(WC_VEHICLE_VIEW, v->index);
	SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
	return true;
}

/**
 * A train waits in a shunting yard for wagon groups ('wait for load').
 * Called every tick while it is loading there.
 * @param v Front of the train.
 */
static void HandleYardWaiting(Train *v)
{
	if (!v->current_order.IsType(OT_LOADING)) {
		ClrBit(v->flags, VRF_YARD_WAITING);
		return;
	}

	/* Look in the store about once a day. */
	if (v->current_order_time % DAY_TICKS == 0) {
		StationID station = v->last_station_visited;
		TileIndex depot = Station::IsValidID(station) ? FindYardDepot(Station::Get(station), v) : INVALID_TILE;
		PlatformLine line;
		if (depot != INVALID_TILE && GetPlatformLine(v, station, line)) AddWaitingGroups(v, station, depot, line);
	}

	/* Got something, or waited as long as the timetable allows. */
	uint max_wait = v->current_order.GetTimetabledWait();
	if (TrainHasWagonGroups(v) || (max_wait > 0 && v->current_order_time >= max_wait)) {
		ClrBit(v->flags, VRF_YARD_WAITING);
		return;
	}

	/* Keep the train from leaving. */
	ClrBit(v->vehicle_flags, VF_LOADING_FINISHED);
}

/**
 * Wagon groups were just stored in a yard depot: give them right away to
 * trains waiting for load in that yard.
 * @param station The yard station.
 * @param depot Its depot.
 * @param owner Owner of the groups.
 */
static void HandOverToWaitingTrains(StationID station, TileIndex depot, Owner owner)
{
	Train *t;
	FOR_ALL_TRAINS(t) {
		if (t->IsPrimaryVehicle() && t->owner == owner && HasBit(t->flags, VRF_YARD_IN_DEPOT) && t->last_station_visited == station && t->tile == depot) {
			TryReleaseFromYardDepot(t);
			continue;
		}
		if (!t->IsPrimaryVehicle() || t->owner != owner || !HasBit(t->flags, VRF_YARD_WAITING)) continue;
		if (t->last_station_visited != station || !t->current_order.IsType(OT_LOADING)) continue;
		PlatformLine line;
		if (!GetPlatformLine(t, station, line)) continue;
		AddWaitingGroups(t, station, depot, line);
	}
}

/**
 * Trains enters a station, send out a news item if it is the first train, and start loading.
 * @param v Train that entered the station.
 * @param station Station visited.
 */
static void TrainEnterStation(Train *v, StationID station)
{
	v->last_station_visited = station;

	/* Arrived at the station of the current order: drop implicit orders that
	 * were not reached, as BeginLoading does, so the implicit and real order
	 * indices agree before the decouple/sort order after it is looked up. */
	if (v->current_order.IsType(OT_GOTO_STATION) && v->current_order.GetDestination() == station) {
		v->DeleteUnreachedImplicitOrders();
	}
	
	Train *u = NULL;
	DecoupleLoad load_trains = DECOUPLE_NO_LOAD;
	const Order *sort_order = v->current_order.GetDestination() == station && v->current_order.GetDecouple() == ODF_DECOUPLE ?
			v->GetOrder(v->cur_real_order_index + 1) : NULL;
	if (sort_order != NULL && sort_order->IsType(OT_DECOUPLE) && sort_order->GetDecoupleSort()) {
		/* Shunting yard: sort the wagon groups, then stop here as usual. */
		v = SortTrainInYard(v, station);
		load_trains = DECOUPLE_LOAD_FIRST;
	} else if (v->current_order.GetDestination() == station && v->current_order.GetDecouple() == ODF_DECOUPLE) {
		bool nothing = NothingToDecouple(v);
		u = DecoupleTrain(v);
		if (u == v && nothing) {
			/* Nothing to decouple: just stop here as usual. */
			load_trains = DECOUPLE_LOAD_FIRST;
		} else if (u == v) {
			/* Decoupling failed (e.g. the train is too short or does not fit
			 * the platform). Keep the orders and just stop here; the decouple
			 * order is skipped when leaving. (Before, the orders were still
			 * split, so a lone locomotive could lose its orders.) */
			load_trains = DECOUPLE_LOAD_FIRST;
			if (v->owner == _local_company) {
				SetDParam(0, v->index);
				AddVehicleAdviceNewsItem(STR_NEWS_ORDER_DECOUPLE_FAILED, v->index);
			}
		} else {
			SplitOrders(v, u, load_trains);
			u->last_station_visited = station;
		}
		/* The second part stands right behind the first one, facing it.
		 * Turn it around so it faces away from the first part. If its way
		 * leads past the first part after all, it turns again when leaving
		 * the station and then waits behind the first part until that one is
		 * out of the way (see IsTrainBlockedAhead()). */
		if (u != v) u = ReverseTrainDirection(u);
	} else {
		load_trains = DECOUPLE_LOAD_FIRST;
	}

	/* check if a train ever visited this station before */
	Station *st = Station::Get(station);
	if (!(st->had_vehicle_of_type & HVOT_TRAIN)) {
		st->had_vehicle_of_type |= HVOT_TRAIN;
		SetDParam(0, st->index);
		AddVehicleNewsItem(
			STR_NEWS_FIRST_TRAIN_ARRIVAL,
			v->owner == _local_company ? NT_ARRIVAL_COMPANY : NT_ARRIVAL_OTHER,
			v->index,
			st->index
		);
		AI::NewEvent(v->owner, new ScriptEventStationFirstVehicle(st->index, v->index));
		Game::NewEvent(new ScriptEventStationFirstVehicle(st->index, v->index));
	}

	if (load_trains & DECOUPLE_LOAD_FIRST) {
		v->force_proceed = TFP_NONE;
		SetWindowDirty(WC_VEHICLE_VIEW, v->index);

		v->BeginLoading();
	}
	if (v != u && load_trains & DECOUPLE_LOAD_SECOND) {
		u->force_proceed = TFP_NONE;
		SetWindowDirty(WC_VEHICLE_VIEW, u->index);

		u->BeginLoading();
	}

	if (load_trains != DECOUPLE_NO_LOAD) {
		TriggerStationRandomisation(st, v->tile, SRT_TRAIN_ARRIVES);
		TriggerStationAnimation(st, v->tile, SAT_TRAIN_ARRIVES);
	}

}

/** Data structure for storing engine speed changes of an acceleration type. */
struct AccelerationSlowdownParams {
	byte small_turn; ///< Speed change due to a small turn.
	byte large_turn; ///< Speed change due to a large turn.
	byte z_up;       ///< Fraction to remove when moving up.
	byte z_down;     ///< Fraction to add when moving down.
};

/** Speed update fractions for each acceleration type. */
static const AccelerationSlowdownParams _accel_slowdown[] = {
	/* normal accel */
	{256 / 4, 256 / 2, 256 / 4, 2}, ///< normal
	{256 / 4, 256 / 2, 256 / 4, 2}, ///< monorail
	{0,       256 / 2, 256 / 4, 2}, ///< maglev
};

/**
 * Modify the speed of the vehicle due to a change in altitude.
 * @param v %Train to update.
 * @param old_z Previous height.
 */
static inline void AffectSpeedByZChange(Train *v, int old_z)
{
	if (old_z == v->z_pos || _settings_game.vehicle.train_acceleration_model != AM_ORIGINAL) return;

	const AccelerationSlowdownParams *asp = &_accel_slowdown[GetRailTypeInfo(v->railtype)->acceleration_type];

	if (old_z < v->z_pos) {
		v->cur_speed -= (v->cur_speed * asp->z_up >> 8);
	} else {
		uint16 spd = v->cur_speed + asp->z_down;
		if (spd <= v->gcache.cached_max_track_speed) v->cur_speed = spd;
	}
}

static bool TrainMovedChangeSignals(TileIndex tile, DiagDirection dir)
{
	if (IsTileType(tile, MP_RAILWAY) &&
			GetRailTileType(tile) == RAIL_TILE_SIGNALS) {
		TrackdirBits tracks = TrackBitsToTrackdirBits(GetTrackBits(tile)) & DiagdirReachesTrackdirs(dir);
		Trackdir trackdir = FindFirstTrackdir(tracks);
		if (UpdateSignalsOnSegment(tile,  TrackdirToExitdir(trackdir), GetTileOwner(tile)) == SIGSEG_PBS && HasSignalOnTrackdir(tile, trackdir)) {
			/* A PBS block with a non-PBS signal facing us? */
			if (!IsPbsSignal(GetSignalType(tile, TrackdirToTrack(trackdir)))) return true;
		}
	}
	return false;
}

/** Tries to reserve track under whole train consist. */
void Train::ReserveTrackUnderConsist() const
{
	for (const Train *u = this; u != NULL; u = u->Next()) {
		switch (u->track) {
			case TRACK_BIT_WORMHOLE:
				TryReserveRailTrack(u->tile, DiagDirToDiagTrack(GetTunnelBridgeDirection(u->tile)));
				break;
			case TRACK_BIT_DEPOT:
				break;
			default:
				TryReserveRailTrack(u->tile, TrackBitsToTrack(u->track));
				break;
		}
	}
}

/**
 * The train vehicle crashed!
 * Update its status and other parts around it.
 * @param flooded Crash was caused by flooding.
 * @return Number of people killed.
 */
uint Train::Crash(bool flooded)
{
	uint pass = 0;
	if (this->IsPrimaryVehicle()) {
		pass += 2; // driver

		/* Remove the reserved path in front of the train if it is not stuck.
		 * Also clear all reserved tracks the train is currently on. */
		if (!HasBit(this->flags, VRF_TRAIN_STUCK)) FreeTrainTrackReservation(this);
		for (const Train *v = this; v != NULL; v = v->Next()) {
			ClearPathReservation(v, v->tile, v->GetVehicleTrackdir());
			if (IsTileType(v->tile, MP_TUNNELBRIDGE)) {
				/* ClearPathReservation will not free the wormhole exit
				 * if the train has just entered the wormhole. */
				SetTunnelBridgeReservation(GetOtherTunnelBridgeEnd(v->tile), false);
			}
		}

		/* we may need to update crossing we were approaching,
		 * but must be updated after the train has been marked crashed */
		TileIndex crossing = TrainApproachingCrossingTile(this);
		if (crossing != INVALID_TILE) UpdateLevelCrossing(crossing);

		/* Remove the loading indicators (if any) */
		HideFillingPercent(&this->fill_percent_te_id);
	}

	pass += this->GroundVehicleBase::Crash(flooded);

	this->crash_anim_pos = flooded ? 4000 : 1; // max 4440, disappear pretty fast when flooded
	return pass;
}

/**
 * Marks train as crashed and creates an AI event.
 * Doesn't do anything if the train is crashed already.
 * @param v first vehicle of chain
 * @return number of victims (including 2 drivers; zero if train was already crashed)
 */
static uint TrainCrashed(Train *v)
{
	uint num = 0;

	/* do not crash train twice */
	if (!(v->vehstatus & VS_CRASHED)) {
		num = v->Crash();
		AI::NewEvent(v->owner, new ScriptEventVehicleCrashed(v->index, v->tile, ScriptEventVehicleCrashed::CRASH_TRAIN));
		Game::NewEvent(new ScriptEventVehicleCrashed(v->index, v->tile, ScriptEventVehicleCrashed::CRASH_TRAIN));
	}

	/* Try to re-reserve track under already crashed train too.
	 * Crash() clears the reservation! */
	v->ReserveTrackUnderConsist();

	return num;
}

/** Temporary data storage for testing collisions. */
struct TrainCollideChecker {
	Train *v; ///< %Vehicle we are testing for collision.
	uint num; ///< Total number of victims if train collided.
};

/**
 * Collision test function.
 * @param v %Train vehicle to test collision with.
 * @param data %Train being examined.
 * @return \c NULL (always continue search)
 */
static Vehicle *FindTrainCollideEnum(Vehicle *v, void *data)
{
	TrainCollideChecker *tcc = (TrainCollideChecker*)data;

	/* not a train or in depot */
	if (v->type != VEH_TRAIN || Train::From(v)->track == TRACK_BIT_DEPOT) return NULL;

	/* do not crash into trains of another company. */
	if (v->owner != tcc->v->owner) return NULL;

	/* get first vehicle now to make most usual checks faster */
	Train *coll = Train::From(v)->First();

	/* can't collide with own wagons */
	if (coll == tcc->v) return NULL;

	int x_diff = v->x_pos - tcc->v->x_pos;
	int y_diff = v->y_pos - tcc->v->y_pos;

	/* Do fast calculation to check whether trains are not in close vicinity
	 * and quickly reject trains distant enough for any collision.
	 * Differences are shifted by 7, mapping range [-7 .. 8] into [0 .. 15]
	 * Differences are then ORed and then we check for any higher bits */
	uint hash = (y_diff + 7) | (x_diff + 7);
	if (hash & ~15) return NULL;

	/* Slower check using multiplication */
	int min_diff = (Train::From(v)->gcache.cached_veh_length + 1) / 2 + (tcc->v->gcache.cached_veh_length + 1) / 2 - 1;
	if (x_diff * x_diff + y_diff * y_diff > min_diff * min_diff) return NULL;

	/* Happens when there is a train under bridge next to bridge head */
	if (abs(v->z_pos - tcc->v->z_pos) > 5) return NULL;

	/* crash both trains */
	tcc->num += TrainCrashed(tcc->v);
	tcc->num += TrainCrashed(coll);

	return NULL; // continue searching
}

/**
 * Checks whether the specified train has a collision with another vehicle. If
 * so, destroys this vehicle, and the other vehicle if its subtype has TS_Front.
 * Reports the incident in a flashy news item, modifies station ratings and
 * plays a sound.
 * @param v %Train to test.
 */
static bool CheckTrainCollision(Train *v)
{
	/* can't collide in depot */
	if (v->track == TRACK_BIT_DEPOT) return false;

	assert(v->track == TRACK_BIT_WORMHOLE || TileVirtXY(v->x_pos, v->y_pos) == v->tile);

	TrainCollideChecker tcc;
	tcc.v = v;
	tcc.num = 0;

	/* find colliding vehicles */
	if (v->track == TRACK_BIT_WORMHOLE) {
		FindVehicleOnPos(v->tile, &tcc, FindTrainCollideEnum);
		FindVehicleOnPos(GetOtherTunnelBridgeEnd(v->tile), &tcc, FindTrainCollideEnum);
	} else {
		FindVehicleOnPosXY(v->x_pos, v->y_pos, &tcc, FindTrainCollideEnum);
	}

	/* any dead -> no crash */
	if (tcc.num == 0) return false;

	SetDParam(0, tcc.num);
	AddVehicleNewsItem(STR_NEWS_TRAIN_CRASH, NT_ACCIDENT, v->index);

	ModifyStationRatingAround(v->tile, v->owner, -160, 30);
	if (_settings_client.sound.disaster) SndPlayVehicleFx(SND_13_BIG_CRASH, v);
	return true;
}

static Vehicle *CheckTrainAtSignal(Vehicle *v, void *data)
{
	if (v->type != VEH_TRAIN || (v->vehstatus & VS_CRASHED)) return NULL;

	Train *t = Train::From(v);
	DiagDirection exitdir = *(DiagDirection *)data;

	/* not front engine of a train, inside wormhole or depot, crashed */
	if (!t->IsPrimaryVehicle() || !(t->track & TRACK_BIT_MASK)) return NULL;

	if (t->cur_speed > 5 || TrainExitDir(t->direction, t->track) != exitdir) return NULL;

	return t;
}

/**
 * Move a vehicle chain one movement stop forwards.
 * @param v First vehicle to move.
 * @param nomove Stop moving this and all following vehicles.
 * @param reverse Set to false to not execute the vehicle reversing. This does not change any other logic.
 * @return True if the vehicle could be moved forward, false otherwise.
 */
bool TrainController(Train *v, Vehicle *nomove, bool reverse)
{
	Train *first = v->First();
	Train *prev;
	bool direction_changed = false; // has direction of any part changed?

	/* For every vehicle after and including the given vehicle */
	for (prev = v->Previous(); v != nomove; prev = v, v = v->Next()) {
		DiagDirection enterdir = DIAGDIR_BEGIN;
		bool update_signals_crossing = false; // will we update signals or crossing state?

		GetNewVehiclePosResult gp = GetNewVehiclePos(v);
		if (v->track != TRACK_BIT_WORMHOLE) {
			/* Not inside tunnel */
			if (gp.old_tile == gp.new_tile) {
				/* Staying in the old tile */
				if (v->track == TRACK_BIT_DEPOT) {
					/* Inside depot */
					gp.x = v->x_pos;
					gp.y = v->y_pos;
				} else {
					/* Not inside depot */

					/* Reverse when we are at the end of the track already, do not move to the new position */
					if (v->IsPrimaryVehicle() && !TrainCheckIfLineEnds(v, reverse)) return false;

					uint32 r = VehicleEnterTile(v, gp.new_tile, gp.x, gp.y);
					if (HasBit(r, VETS_CANNOT_ENTER)) {
						goto invalid_rail;
					}
					if (HasBit(r, VETS_ENTERED_STATION)) {
						/* The new position is the end of the platform */
						TrainEnterStation(v, r >> VETS_STATION_ID_OFFSET);
					}
				}
			} else {
				/* A new tile is about to be entered. */

				/* Determine what direction we're entering the new tile from */
				enterdir = DiagdirBetweenTiles(gp.old_tile, gp.new_tile);
				assert(IsValidDiagDirection(enterdir));

				/* Get the status of the tracks in the new tile and mask
				 * away the bits that aren't reachable. */
				TrackStatus ts = GetTileTrackStatus(gp.new_tile, TRANSPORT_RAIL, 0, ReverseDiagDir(enterdir));
				TrackdirBits reachable_trackdirs = DiagdirReachesTrackdirs(enterdir);

				TrackdirBits trackdirbits = TrackStatusToTrackdirBits(ts) & reachable_trackdirs;
				TrackBits red_signals = TrackdirBitsToTrackBits(TrackStatusToRedSignals(ts) & reachable_trackdirs);

				TrackBits bits = TrackdirBitsToTrackBits(trackdirbits);
				if (_settings_game.pf.forbid_90_deg && prev == NULL) {
					/* We allow wagons to make 90 deg turns, because forbid_90_deg
					 * can be switched on halfway a turn */
					bits &= ~TrackCrossesTracks(FindFirstTrack(v->track));
				}

				if (bits == TRACK_BIT_NONE) goto invalid_rail;

				/* Check if the new tile constrains tracks that are compatible
				 * with the current train, if not, bail out. */
				if (!CheckCompatibleRail(v, gp.new_tile)) goto invalid_rail;

				TrackBits chosen_track;
				if (prev == NULL) {
					/* Currently the locomotive is active. Determine which one of the
					 * available tracks to choose */
					chosen_track = TrackToTrackBits(ChooseTrainTrack(v, gp.new_tile, enterdir, bits, false, NULL, true));
					assert(chosen_track & (bits | GetReservedTrackbits(gp.new_tile)));

					if (v->force_proceed != TFP_NONE && IsPlainRailTile(gp.new_tile) && HasSignals(gp.new_tile)) {
						/* For each signal we find decrease the counter by one.
						 * We start at two, so the first signal we pass decreases
						 * this to one, then if we reach the next signal it is
						 * decreased to zero and we won't pass that new signal. */
						Trackdir dir = FindFirstTrackdir(trackdirbits);
						if (HasSignalOnTrackdir(gp.new_tile, dir) ||
								(HasSignalOnTrackdir(gp.new_tile, ReverseTrackdir(dir)) &&
								GetSignalType(gp.new_tile, TrackdirToTrack(dir)) != SIGTYPE_PBS)) {
							/* However, we do not want to be stopped by PBS signals
							 * entered via the back. */
							v->force_proceed = (v->force_proceed == TFP_SIGNAL) ? TFP_STUCK : TFP_NONE;
							SetWindowDirty(WC_VEHICLE_VIEW, v->index);
						}
					}

					/* Check if it's a red signal and that force proceed is not clicked. */
					if ((red_signals & chosen_track) && v->force_proceed == TFP_NONE) {
						/* In front of a red signal */
						Trackdir i = FindFirstTrackdir(trackdirbits);

						/* Don't handle stuck trains here. */
						if (HasBit(v->flags, VRF_TRAIN_STUCK)) return false;

						if (!HasSignalOnTrackdir(gp.new_tile, ReverseTrackdir(i))) {
							v->cur_speed = 0;
							v->subspeed = 0;
							v->progress = 255 - 100;
							if (!_settings_game.pf.reverse_at_signals || ++v->wait_counter < _settings_game.pf.wait_oneway_signal * 20) return false;
						} else if (HasSignalOnTrackdir(gp.new_tile, i)) {
							v->cur_speed = 0;
							v->subspeed = 0;
							v->progress = 255 - 10;
							if (!_settings_game.pf.reverse_at_signals || ++v->wait_counter < _settings_game.pf.wait_twoway_signal * 73) {
								DiagDirection exitdir = TrackdirToExitdir(i);
								TileIndex o_tile = TileAddByDiagDir(gp.new_tile, exitdir);

								exitdir = ReverseDiagDir(exitdir);

								/* check if a train is waiting on the other side */
								if (!HasVehicleOnPos(o_tile, &exitdir, &CheckTrainAtSignal)) return false;
							}
						}

						/* If we would reverse but are currently in a PBS block and
						 * reversing of stuck trains is disabled, don't reverse.
						 * This does not apply if the reason for reversing is a one-way
						 * signal blocking us, because a train would then be stuck forever. */
						if (!_settings_game.pf.reverse_at_signals && !HasOnewaySignalBlockingTrackdir(gp.new_tile, i) &&
								UpdateSignalsOnSegment(v->tile, enterdir, v->owner) == SIGSEG_PBS) {
							v->wait_counter = 0;
							return false;
						}
						goto reverse_train_direction;
					} else {
						TryReserveRailTrack(gp.new_tile, TrackBitsToTrack(chosen_track), false);
					}
				} else {
					/* The wagon is active, simply follow the prev vehicle. */
					if (prev->tile == gp.new_tile) {
						/* Choose the same track as prev */
						if (prev->track == TRACK_BIT_WORMHOLE) {
							/* Vehicles entering tunnels enter the wormhole earlier than for bridges.
							 * However, just choose the track into the wormhole. */
							assert(IsTunnel(prev->tile));
							chosen_track = bits;
						} else {
							chosen_track = prev->track;
						}
					} else {
						/* Choose the track that leads to the tile where prev is.
						 * This case is active if 'prev' is already on the second next tile, when 'v' just enters the next tile.
						 * I.e. when the tile between them has only space for a single vehicle like
						 *  1) horizontal/vertical track tiles and
						 *  2) some orientations of tunnel entries, where the vehicle is already inside the wormhole at 8/16 from the tile edge.
						 *     Is also the train just reversing, the wagon inside the tunnel is 'on' the tile of the opposite tunnel entry.
						 */
						static const TrackBits _connecting_track[DIAGDIR_END][DIAGDIR_END] = {
							{TRACK_BIT_X,     TRACK_BIT_LOWER, TRACK_BIT_NONE,  TRACK_BIT_LEFT },
							{TRACK_BIT_UPPER, TRACK_BIT_Y,     TRACK_BIT_LEFT,  TRACK_BIT_NONE },
							{TRACK_BIT_NONE,  TRACK_BIT_RIGHT, TRACK_BIT_X,     TRACK_BIT_UPPER},
							{TRACK_BIT_RIGHT, TRACK_BIT_NONE,  TRACK_BIT_LOWER, TRACK_BIT_Y    }
						};
						DiagDirection exitdir = DiagdirBetweenTiles(gp.new_tile, prev->tile);
						assert(IsValidDiagDirection(exitdir));
						chosen_track = _connecting_track[enterdir][exitdir];
					}
					chosen_track &= bits;
				}

				/* Make sure chosen track is a valid track */
				assert(
						chosen_track == TRACK_BIT_X     || chosen_track == TRACK_BIT_Y ||
						chosen_track == TRACK_BIT_UPPER || chosen_track == TRACK_BIT_LOWER ||
						chosen_track == TRACK_BIT_LEFT  || chosen_track == TRACK_BIT_RIGHT);

				/* Update XY to reflect the entrance to the new tile, and select the direction to use */
				const byte *b = _initial_tile_subcoord[FIND_FIRST_BIT(chosen_track)][enterdir];
				gp.x = (gp.x & ~0xF) | b[0];
				gp.y = (gp.y & ~0xF) | b[1];
				Direction chosen_dir = (Direction)b[2];

				/* Call the landscape function and tell it that the vehicle entered the tile */
				uint32 r = VehicleEnterTile(v, gp.new_tile, gp.x, gp.y);
				if (HasBit(r, VETS_CANNOT_ENTER)) {
					goto invalid_rail;
				}

				if (!HasBit(r, VETS_ENTERED_WORMHOLE)) {
					Track track = FindFirstTrack(chosen_track);
					Trackdir tdir = TrackDirectionToTrackdir(track, chosen_dir);
					if (v->IsPrimaryVehicle() && HasPbsSignalOnTrackdir(gp.new_tile, tdir)) {
						SetSignalStateByTrackdir(gp.new_tile, tdir, SIGNAL_STATE_RED);
						MarkTileDirtyByTile(gp.new_tile);
					}

					/* Clear any track reservation when the last vehicle leaves the tile */
					if (v->Next() == NULL) ClearPathReservation(v, v->tile, v->GetVehicleTrackdir());

					v->tile = gp.new_tile;

					if (GetTileRailType(gp.new_tile) != GetTileRailType(gp.old_tile)) {
						v->First()->ConsistChanged(CCF_TRACK);
					}

					v->track = chosen_track;
					assert(v->track);
				}

				/* We need to update signal status, but after the vehicle position hash
				 * has been updated by UpdateInclination() */
				update_signals_crossing = true;

				if (chosen_dir != v->direction) {
					if (prev == NULL && _settings_game.vehicle.train_acceleration_model == AM_ORIGINAL) {
						const AccelerationSlowdownParams *asp = &_accel_slowdown[GetRailTypeInfo(v->railtype)->acceleration_type];
						DirDiff diff = DirDifference(v->direction, chosen_dir);
						v->cur_speed -= (diff == DIRDIFF_45RIGHT || diff == DIRDIFF_45LEFT ? asp->small_turn : asp->large_turn) * v->cur_speed >> 8;
					}
					direction_changed = true;
					v->direction = chosen_dir;
				}

				if (v->IsPrimaryVehicle()) {
					v->wait_counter = 0;

					/* If we are approaching a crossing that is reserved, play the sound now. */
					TileIndex crossing = TrainApproachingCrossingTile(v);
					if (crossing != INVALID_TILE && HasCrossingReservation(crossing) && _settings_client.sound.ambient) SndPlayTileFx(SND_0E_LEVEL_CROSSING, crossing);

					/* Always try to extend the reservation when entering a tile. */
					CheckNextTrainTile(v);
				}

				if (HasBit(r, VETS_ENTERED_STATION)) {
					/* The new position is the location where we want to stop */
					TrainEnterStation(v, r >> VETS_STATION_ID_OFFSET);
				}
			}
		} else {
			if (IsTileType(gp.new_tile, MP_TUNNELBRIDGE) && HasBit(VehicleEnterTile(v, gp.new_tile, gp.x, gp.y), VETS_ENTERED_WORMHOLE)) {
				/* Perform look-ahead on tunnel exit. */
				if (v->IsPrimaryVehicle()) {
					TryReserveRailTrack(gp.new_tile, DiagDirToDiagTrack(GetTunnelBridgeDirection(gp.new_tile)));
					CheckNextTrainTile(v);
				}
				/* Prevent v->UpdateInclination() being called with wrong parameters.
				 * This could happen if the train was reversed inside the tunnel/bridge. */
				if (gp.old_tile == gp.new_tile) {
					gp.old_tile = GetOtherTunnelBridgeEnd(gp.old_tile);
				}
			} else {
				v->x_pos = gp.x;
				v->y_pos = gp.y;
				v->UpdatePosition();
				if ((v->vehstatus & VS_HIDDEN) == 0) v->Vehicle::UpdateViewport(true);
				continue;
			}
		}

		/* update image of train, as well as delta XY */
		v->UpdateDeltaXY(v->direction);

		v->x_pos = gp.x;
		v->y_pos = gp.y;
		v->UpdatePosition();

		/* update the Z position of the vehicle */
		int old_z = v->UpdateInclination(gp.new_tile != gp.old_tile, false);

		if (prev == NULL) {
			/* This is the first vehicle in the train */
			AffectSpeedByZChange(v, old_z);
		}

		if (update_signals_crossing) {
			if (v->IsPrimaryVehicle()) {
				if (TrainMovedChangeSignals(gp.new_tile, enterdir)) {
					/* We are entering a block with PBS signals right now, but
					 * not through a PBS signal. This means we don't have a
					 * reservation right now. As a conventional signal will only
					 * ever be green if no other train is in the block, getting
					 * a path should always be possible. If the player built
					 * such a strange network that it is not possible, the train
					 * will be marked as stuck and the player has to deal with
					 * the problem. */
					if ((!HasReservedTracks(gp.new_tile, v->track) &&
							!TryReserveRailTrack(gp.new_tile, FindFirstTrack(v->track))) ||
							!TryPathReserve(v)) {
						MarkTrainAsStuck(v);
					}
				}
			}

			/* Signals can only change when the first
			 * (above) or the last vehicle moves. */
			if (v->Next() == NULL) {
				TrainMovedChangeSignals(gp.old_tile, ReverseDiagDir(enterdir));
				if (IsLevelCrossingTile(gp.old_tile)) UpdateLevelCrossing(gp.old_tile);
			}
		}

		/* Do not check on every tick to save some computing time. */
		if (v->IsPrimaryVehicle() && v->tick_counter % _settings_game.pf.path_backoff_interval == 0) CheckNextTrainTile(v);
	}

	if (direction_changed) first->tcache.cached_max_curve_speed = first->GetCurveSpeedLimit();

	return true;

invalid_rail:
	/* We've reached end of line?? */
	if (prev != NULL) error("Disconnecting train");

reverse_train_direction:
	if (reverse) {
		v->wait_counter = 0;
		v->cur_speed = 0;
		v->subspeed = 0;
		SetBit(v->flags, VRF_REVERSING);
	}

	return false;
}

/**
 * Collect trackbits of all crashed train vehicles on a tile
 * @param v Vehicle passed from Find/HasVehicleOnPos()
 * @param data trackdirbits for the result
 * @return NULL to iterate over all vehicles on the tile.
 */
static Vehicle *CollectTrackbitsFromCrashedVehiclesEnum(Vehicle *v, void *data)
{
	TrackBits *trackbits = (TrackBits *)data;

	if (v->type == VEH_TRAIN && (v->vehstatus & VS_CRASHED) != 0) {
		TrackBits train_tbits = Train::From(v)->track;
		if (train_tbits == TRACK_BIT_WORMHOLE) {
			/* Vehicle is inside a wormhole, v->track contains no useful value then. */
			*trackbits |= DiagDirToDiagTrackBits(GetTunnelBridgeDirection(v->tile));
		} else if (train_tbits != TRACK_BIT_DEPOT) {
			*trackbits |= train_tbits;
		}
	}

	return NULL;
}

/**
 * Deletes/Clears the last wagon of a crashed train. It takes the engine of the
 * train, then goes to the last wagon and deletes that. Each call to this function
 * will remove the last wagon of a crashed train. If this wagon was on a crossing,
 * or inside a tunnel/bridge, recalculate the signals as they might need updating
 * @param v the Vehicle of which last wagon is to be removed
 */
static void DeleteLastWagon(Train *v)
{
	Train *first = v->First();

	/* Go to the last wagon and delete the link pointing there
	 * *u is then the one-before-last wagon, and *v the last
	 * one which will physically be removed */
	Train *u = v;
	for (; v->Next() != NULL; v = v->Next()) u = v;
	u->SetNext(NULL);

	if (first != v) {
		/* Recalculate cached train properties */
		first->ConsistChanged(CCF_ARRANGE);
		/* Update the depot window if the first vehicle is in depot -
		 * if v == first, then it is updated in PreDestructor() */
		if (first->track == TRACK_BIT_DEPOT) {
			SetWindowDirty(WC_VEHICLE_DEPOT, first->tile);
		}
		v->last_station_visited = first->last_station_visited; // for PreDestructor
	}

	/* 'v' shouldn't be accessed after it has been deleted */
	TrackBits trackbits = v->track;
	TileIndex tile = v->tile;
	Owner owner = v->owner;

	delete v;
	v = NULL; // make sure nobody will try to read 'v' anymore

	if (trackbits == TRACK_BIT_WORMHOLE) {
		/* Vehicle is inside a wormhole, v->track contains no useful value then. */
		trackbits = DiagDirToDiagTrackBits(GetTunnelBridgeDirection(tile));
	}

	Track track = TrackBitsToTrack(trackbits);
	if (HasReservedTracks(tile, trackbits)) {
		UnreserveRailTrack(tile, track);

		/* If there are still crashed vehicles on the tile, give the track reservation to them */
		TrackBits remaining_trackbits = TRACK_BIT_NONE;
		FindVehicleOnPos(tile, &remaining_trackbits, CollectTrackbitsFromCrashedVehiclesEnum);

		/* It is important that these two are the first in the loop, as reservation cannot deal with every trackbit combination */
		assert(TRACK_BEGIN == TRACK_X && TRACK_Y == TRACK_BEGIN + 1);
		Track t;
		FOR_EACH_SET_TRACK(t, remaining_trackbits) TryReserveRailTrack(tile, t);
	}

	/* check if the wagon was on a road/rail-crossing */
	if (IsLevelCrossingTile(tile)) UpdateLevelCrossing(tile);

	/* Update signals */
	if (IsTileType(tile, MP_TUNNELBRIDGE) || IsRailDepotTile(tile)) {
		UpdateSignalsOnSegment(tile, INVALID_DIAGDIR, owner);
	} else {
		SetSignalsOnBothDir(tile, track, owner);
	}
}

/**
 * Rotate all vehicles of a (crashed) train chain randomly to animate the crash.
 * @param v First crashed vehicle.
 */
static void ChangeTrainDirRandomly(Train *v)
{
	static const DirDiff delta[] = {
		DIRDIFF_45LEFT, DIRDIFF_SAME, DIRDIFF_SAME, DIRDIFF_45RIGHT
	};

	do {
		/* We don't need to twist around vehicles if they're not visible */
		if (!(v->vehstatus & VS_HIDDEN)) {
			v->direction = ChangeDir(v->direction, delta[GB(Random(), 0, 2)]);
			/* Refrain from updating the z position of the vehicle when on
			 * a bridge, because UpdateInclination() will put the vehicle under
			 * the bridge in that case */
			if (v->track != TRACK_BIT_WORMHOLE) {
				v->UpdatePosition();
				v->UpdateInclination(false, true);
			} else {
				v->UpdateViewport(false, true);
			}
		}
	} while ((v = v->Next()) != NULL);
}

/**
 * Handle a crashed train.
 * @param v First train vehicle.
 * @return %Vehicle chain still exists.
 */
static bool HandleCrashedTrain(Train *v)
{
	int state = ++v->crash_anim_pos;

	if (state == 4 && !(v->vehstatus & VS_HIDDEN)) {
		CreateEffectVehicleRel(v, 4, 4, 8, EV_EXPLOSION_LARGE);
	}

	uint32 r;
	if (state <= 200 && Chance16R(1, 7, r)) {
		int index = (r * 10 >> 16);

		Vehicle *u = v;
		do {
			if (--index < 0) {
				r = Random();

				CreateEffectVehicleRel(u,
					GB(r,  8, 3) + 2,
					GB(r, 16, 3) + 2,
					GB(r,  0, 3) + 5,
					EV_EXPLOSION_SMALL);
				break;
			}
		} while ((u = u->Next()) != NULL);
	}

	if (state <= 240 && !(v->tick_counter & 3)) ChangeTrainDirRandomly(v);

	if (state >= 4440 && !(v->tick_counter & 0x1F)) {
		bool ret = v->Next() != NULL;
		DeleteLastWagon(v);
		return ret;
	}

	return true;
}

/** Maximum speeds for train that is broken down or approaching line end */
static const uint16 _breakdown_speeds[16] = {
	225, 210, 195, 180, 165, 150, 135, 120, 105, 90, 75, 60, 45, 30, 15, 15
};


/**
 * Train is approaching line end, slow down and possibly reverse
 *
 * @param v front train engine
 * @param signal not line end, just a red signal
 * @param reverse Set to false to not execute the vehicle reversing. This does not change any other logic.
 * @return true iff we did NOT have to reverse
 */
static bool TrainApproachingLineEnd(Train *v, bool signal, bool reverse)
{
	/* Calc position within the current tile */
	uint x = v->x_pos & 0xF;
	uint y = v->y_pos & 0xF;

	/* for diagonal directions, 'x' will be 0..15 -
	 * for other directions, it will be 1, 3, 5, ..., 15 */
	switch (v->direction) {
		case DIR_N : x = ~x + ~y + 25; break;
		case DIR_NW: x = y;            FALLTHROUGH;
		case DIR_NE: x = ~x + 16;      break;
		case DIR_E : x = ~x + y + 9;   break;
		case DIR_SE: x = y;            break;
		case DIR_S : x = x + y - 7;    break;
		case DIR_W : x = ~y + x + 9;   break;
		default: break;
	}

	/* Do not reverse when approaching red signal. Make sure the vehicle's front
	 * does not cross the tile boundary when we do reverse, but as the vehicle's
	 * location is based on their center, use half a vehicle's length as offset.
	 * Multiply the half-length by two for straight directions to compensate that
	 * we only get odd x offsets there. */
	if (!signal && x + (v->gcache.cached_veh_length + 1) / 2 * (IsDiagonalDirection(v->direction) ? 1 : 2) >= TILE_SIZE) {
		/* we are too near the tile end, reverse now */
		v->cur_speed = 0;
		if (reverse) SetBit(v->flags, VRF_REVERSING);
		return false;
	}

	/* slow down */
	v->vehstatus |= VS_TRAIN_SLOWING;
	uint16 break_speed = _breakdown_speeds[x & 0xF];
	if (break_speed < v->cur_speed) v->cur_speed = break_speed;

	return true;
}


/**
 * Determines whether train would like to leave the tile
 * @param v train to test
 * @return true iff vehicle is NOT entering or inside a depot or tunnel/bridge
 */
static bool TrainCanLeaveTile(const Train *v)
{
	/* Exit if inside a tunnel/bridge or a depot */
	if (v->track == TRACK_BIT_WORMHOLE || v->track == TRACK_BIT_DEPOT) return false;

	TileIndex tile = v->tile;

	/* entering a tunnel/bridge? */
	if (IsTileType(tile, MP_TUNNELBRIDGE)) {
		DiagDirection dir = GetTunnelBridgeDirection(tile);
		if (DiagDirToDir(dir) == v->direction) return false;
	}

	/* entering a depot? */
	if (IsRailDepotTile(tile)) {
		DiagDirection dir = ReverseDiagDir(GetRailDepotDirection(tile));
		if (DiagDirToDir(dir) == v->direction) return false;
	}

	return true;
}


/**
 * Determines whether train is approaching a rail-road crossing
 *   (thus making it barred)
 * @param v front engine of train
 * @return TileIndex of crossing the train is approaching, else INVALID_TILE
 * @pre v in non-crashed front engine
 */
static TileIndex TrainApproachingCrossingTile(const Train *v)
{
	assert(v->IsPrimaryVehicle());
	assert(!(v->vehstatus & VS_CRASHED));

	if (!TrainCanLeaveTile(v)) return INVALID_TILE;

	DiagDirection dir = TrainExitDir(v->direction, v->track);
	TileIndex tile = v->tile + TileOffsByDiagDir(dir);

	/* not a crossing || wrong axis || unusable rail (wrong type or owner) */
	if (!IsLevelCrossingTile(tile) || DiagDirToAxis(dir) == GetCrossingRoadAxis(tile) ||
			!CheckCompatibleRail(v, tile)) {
		return INVALID_TILE;
	}

	return tile;
}


/**
 * Reserve a path again for a train standing still (as after reversing).
 * @param v Front of the train.
 */
static void ReservePathAfterCouple(Train *v)
{
	DiagDirection dir = TrainExitDir(v->direction, v->track);
	if (IsRailDepotTile(v->tile) || IsTileType(v->tile, MP_TUNNELBRIDGE)) dir = INVALID_DIAGDIR;

	if (UpdateSignalsOnSegment(v->tile, dir, v->owner) == SIGSEG_PBS || _settings_game.pf.reserve_paths) {
		bool first_tile_okay = !(IsTileType(v->tile, MP_RAILWAY) &&
			HasSignalOnTrackdir(v->tile, v->GetVehicleTrackdir()) &&
			!IsPbsSignal(GetSignalType(v->tile, FindFirstTrack(v->track))));
		if (IsRailDepotTile(v->tile) && TrackdirToExitdir(v->GetVehicleTrackdir()) == GetRailDepotDirection(v->tile)) first_tile_okay = false;
		if (IsRailStationTile(v->tile)) SetRailStationPlatformReservation(v->tile, TrackdirToExitdir(v->GetVehicleTrackdir()), true);
		if (TryPathReserve(v, false, first_tile_okay)) {
			CheckNextTrainTile(v);
		} else if (v->current_order.GetType() != OT_LOADING) {
			MarkTrainAsStuck(v);
		}
	}
}

/**
 * Checks for line end. Also, bars crossing at next tile if needed
 *
 * @param v vehicle we are checking
 * @param reverse Set to false to not execute the vehicle reversing. This does not change any other logic.
 * @return true iff we did NOT have to reverse
 */
static bool TrainCheckIfLineEnds(Train *v, bool reverse)
{
	/* First, handle broken down train */

	int t = v->breakdown_ctr;
	if (t > 1) {
		v->vehstatus |= VS_TRAIN_SLOWING;

		uint16 break_speed = _breakdown_speeds[GB(~t, 4, 4)];
		if (break_speed < v->cur_speed) v->cur_speed = break_speed;
	} else {
		v->vehstatus &= ~VS_TRAIN_SLOWING;
	}

	if (!TrainCanLeaveTile(v)) return true;

	/* Determine the non-diagonal direction in which we will exit this tile */
	DiagDirection dir = TrainExitDir(v->direction, v->track);
	/* Calculate next tile */
	TileIndex tile = v->tile + TileOffsByDiagDir(dir);

	/* Determine the track status on the next tile */
	TrackStatus ts = GetTileTrackStatus(tile, TRANSPORT_RAIL, 0, ReverseDiagDir(dir));
	TrackdirBits reachable_trackdirs = DiagdirReachesTrackdirs(dir);

	TrackdirBits trackdirbits = TrackStatusToTrackdirBits(ts) & reachable_trackdirs;
	TrackdirBits red_signals = TrackStatusToRedSignals(ts) & reachable_trackdirs;

	/* We are sure the train is not entering a depot, it is detected above */

	/* mask unreachable track bits if we are forbidden to do 90deg turns */
	TrackBits bits = TrackdirBitsToTrackBits(trackdirbits);
	if (_settings_game.pf.forbid_90_deg) {
		bits &= ~TrackCrossesTracks(FindFirstTrack(v->track));
	}

	/* no suitable trackbits at all || unusable rail (wrong type or owner) */
	if (bits == TRACK_BIT_NONE || !CheckCompatibleRail(v, tile)) {
		return TrainApproachingLineEnd(v, false, reverse);
	}

	/* approaching red signal */
	if ((trackdirbits & red_signals) != 0) return TrainApproachingLineEnd(v, true, reverse);

	/* approaching a rail/road crossing? then make it red */
	if (IsLevelCrossingTile(tile)) MaybeBarCrossingWithSound(tile);

	return true;
}

static bool TryTrainCouple(Train *v, Train *u)
{
	TrainList original_src;
	TrainList original_dst;

	MakeTrainBackup(original_src, v);
	MakeTrainBackup(original_dst, u);
	
	Train *u_head = u;
	Train *v_last = v->Last();
	//ArrangeTrains(Train **dst_head, Train *dst, Train **src_head, Train *src, bool move_chain);
	ArrangeTrains(&v, v_last, &u_head, u, true);

	CommandCost ret = CheckTrainAttachment(v);
	bool ok = v->ConsistChanged(CCF_ARRANGE_CHECK);
	
	if (ret.Failed() || !ok) {
		/* Restore the train we had. */
		RestoreTrainBackup(original_src);
		RestoreTrainBackup(original_dst);
		
		v->ConsistChanged(CCF_ARRANGE_STATION);
		u->ConsistChanged(CCF_ARRANGE_STATION);
		return false;
	}
	return true;
}

static void Couple(Train *v, Train *u, bool train_u_reversed)
{
	if (train_u_reversed) {
		ReverseTrainDirection(u);
		/* Reverse swap first and last vehicle */
		u = u->First();
	}
	/* Both trains are still on their own orders: their wagon groups take over
	 * where they are in them (the coupling train stands at its 'go to couple',
	 * the waiting one at its 'wait for couple'). */
	PrepareGroupsForCouple(v);
	PrepareGroupsForCouple(u);
	/* The order after the 'go to couple'; when it is a conditional order, it is
	 * evaluated again once the trains are joined (it may count their vehicles). */
	VehicleOrderID after_couple = v->GetNumOrders() > 0 ? (v->cur_real_order_index + 1) % v->GetNumOrders() : INVALID_VEH_ORDER_ID;
	v->IncrementImplicitOrderIndex();
	ProcessOrders(v);
	ReverseTrainDirection(v);
	v = v->First();

	Train *v_last = v->Last();
	
	if (!TryTrainCouple(v, u)) {
		if (v->owner == _local_company) {
			SetDParam(0, v->index);
			SetDParam(1, u->index);
			AddVehicleAdviceNewsItem(STR_NEWS_ORDER_COUPLE_FAILED, v->index);
		}
		return;
	}
	
	/* Delete orders, group stuff and the unit number as we're not the
	 * front of any vehicle anymore. */
	 
	DeleteWindowById(WC_VEHICLE_VIEW, u->index);
	DeleteWindowById(WC_VEHICLE_ORDERS, u->index);
	DeleteWindowById(WC_VEHICLE_REFIT, u->index);
	DeleteWindowById(WC_VEHICLE_DETAILS, u->index);
	DeleteWindowById(WC_VEHICLE_TIMETABLE, u->index);
	DeleteNewGRFInspectWindow(GSF_TRAINS, u->index);
	SetWindowDirty(WC_COMPANY, _current_company);
	

	DeleteVehicleOrders(u);
	RemoveVehicleFromGroup(u);
	u->unitnumber = 0;
	GroupStatistics::CountVehicle(u, -1);
	
	v->profit_this_year += u->profit_this_year;
	v->profit_last_year += u->profit_last_year;
	
	u->profit_last_year = 0;
	u->profit_this_year = 0;
	
	u->ClearFrontWagon();
	u->ClearFrontEngine();
	
	NormaliseTrainHead(v, CCF_ARRANGE_STATION);
	
	AdvanceWagonsAfterCouple(v_last);

	/* A conditional order right after the 'go to couple' must see the coupled
	 * train (e.g. its number of vehicles): evaluate it again, and find the
	 * path to wherever it leads. */
	const Order *next = after_couple != INVALID_VEH_ORDER_ID ? v->GetOrder(after_couple) : NULL;
	if (next != NULL && next->IsType(OT_CONDITIONAL)) {
		v->cur_real_order_index = after_couple;
		v->cur_implicit_order_index = after_couple;
		ProcessOrders(v);
		FreeTrainTrackReservation(v);
		ReservePathAfterCouple(v);
	}

	InvalidateWindowClassesData(WC_TRAINS_LIST, 0);
	if (CheckReverseTrain(v)) SetBit(v->flags, VRF_REVERSING);
}

/**
 * The next station a list of orders leads to.
 * @param v Vehicle whose orders to look at.
 * @param start Index of the first order to look at.
 * @param skip A station to skip (where we are now), or INVALID_STATION.
 * @return The next station, or INVALID_STATION if there is none.
 */
static StationID NextStationInOrders(const Vehicle *v, VehicleOrderID start, StationID skip)
{
	int num = v->GetNumOrders();
	for (int i = 0; i < num; i++) {
		const Order *o = v->GetOrder((start + i) % num);
		if (o == NULL) break;
		if (!o->IsType(OT_GOTO_STATION)) continue;
		if (o->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) continue;
		if (o->GetDestination() == skip) continue;
		return o->GetDestination();
	}
	return INVALID_STATION;
}

/**
 * Same as #NextStationInOrders, for saved own orders of a wagon group.
 * @param first First saved order.
 * @param start Index of the first order to look at.
 * @param skip A station to skip, or INVALID_STATION.
 * @return The next station, or INVALID_STATION if there is none.
 */
static StationID NextStationInSavedOrders(const Order *first, VehicleOrderID start, StationID skip)
{
	int num = 0;
	for (const Order *o = first; o != NULL; o = o->next) num++;
	for (int i = 0; i < num; i++) {
		int index = (start + i) % num;
		const Order *o = first;
		for (int j = 0; j < index; j++) o = o->next;
		if (!o->IsType(OT_GOTO_STATION)) continue;
		if (o->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) continue;
		if (o->GetDestination() == skip) continue;
		return o->GetDestination();
	}
	return INVALID_STATION;
}

/**
 * Check the 'same destination' condition of a 'go to couple' order:
 * the waiting train must go to the same next station as the coupling train.
 * The station where the waiting train stands is not counted.
 * @param v The train that wants to couple.
 * @param u The waiting train.
 * @return true if the trains may couple.
 */
bool CoupleDestinationMatches(const Train *v, const Train *u)
{
	if (v == NULL || !v->current_order.IsType(OT_GOTO_COUPLE) || !v->current_order.GetCoupleSameDestination()) return true;

	StationID here = IsRailStationTile(u->tile) ? GetStationIndex(u->tile) : INVALID_STATION;
	StationID ours = NextStationInOrders(v, v->cur_real_order_index + 1, here);
	StationID theirs = NextStationInOrders(u, u->cur_real_order_index + 1, here);
	return ours != INVALID_STATION && ours == theirs;
}

/**
 * May train \a v, which is going to couple, couple train \a u?
 * Checks all conditions of the 'go to couple' order.
 * @param v The train that wants to couple.
 * @param u A train.
 * @return true if \a u is waiting and fits the order of \a v.
 */
static bool IsCoupleTarget(const Train *v, const Train *u)
{
	if (!v->current_order.IsType(OT_GOTO_COUPLE) || !u->current_order.IsType(OT_WAIT_COUPLE)) return false;
	const Order &o = v->current_order;
	switch (o.GetCoupleLoad()) {
		case ODC_IS_EMPTY: if (u->cargo.StoredCount() != 0) return false; break;
		case ODC_IS_FULL:  if (u->cargo.StoredCount() != u->cargo_cap) return false; break;
		default: break;
	}
	if (o.HasCoupleCargoType()) {
		bool found = false;
		for (const Train *w = u; w != NULL; w = w->Next()) {
			if (w->cargo_type == o.GetCoupleCargoType()) found = true;
		}
		if (!found) return false;
	}
	if (o.GetNumCouple() != 0 && o.GetNumCouple() != CountVehiclesInVehicles(u)) return false;
	return CoupleDestinationMatches(v, u);
}

/** Data for #WaitingTrainAheadEnum. */
struct WaitingTrainAheadData {
	const Train *self; ///< The coupling train.
	int dx, dy;        ///< Unit vector of its direction.
	const Train *best; ///< Closest vehicle of a waiting train found so far.
	int best_dist;     ///< Its distance.
};

/** Find a vehicle of a train waiting for coupling, ahead of the coupling train. */
static Vehicle *WaitingTrainAheadEnum(Vehicle *v, void *data)
{
	WaitingTrainAheadData *d = (WaitingTrainAheadData *)data;
	if (v->type != VEH_TRAIN || (v->vehstatus & VS_CRASHED)) return NULL;
	const Train *first = Train::From(v)->First();
	if (first == d->self || !first->current_order.IsType(OT_WAIT_COUPLE)) return NULL;

	int dist = (v->x_pos - d->self->x_pos) * d->dx + (v->y_pos - d->self->y_pos) * d->dy;
	if (dist < 0) return NULL;
	if (d->best == NULL || dist < d->best_dist) {
		d->best = Train::From(v);
		d->best_dist = dist;
	}
	return NULL;
}

/**
 * Find a train waiting for coupling right in front of a train.
 * Used when following the path reservation does not lead to it, e.g. because
 * the waiting train has itself reserved a piece of track beyond its front,
 * so the followed reservation ends behind the waiting train.
 * @param v The coupling train.
 * @return A vehicle of the waiting train, or NULL.
 */
static Vehicle *FindWaitingTrainAhead(const Train *v)
{
	WaitingTrainAheadData d;
	d.self = v;
	TileIndexDiffC diff = TileIndexDiffCByDiagDir(DirToDiagDir(v->direction));
	d.dx = diff.x;
	d.dy = diff.y;
	d.best = NULL;
	d.best_dist = 0;

	FindVehicleOnPos(v->tile, &d, &WaitingTrainAheadEnum);
	TileIndex ahead = TileAddByDiagDir(v->tile, DirToDiagDir(v->direction));
	if (IsValidTile(ahead)) FindVehicleOnPos(ahead, &d, &WaitingTrainAheadEnum);
	return const_cast<Train *>(d.best);
}

static Train *GetCouplePosition(Train *v, bool &reverse)
{
	Vehicle *other_vehicle = NULL;
	FollowTrainReservation(v, v->tile, v->GetVehicleTrackdir(), &other_vehicle);

	/* The reservation may lead past the waiting train; then look right in front of us. */
	if (other_vehicle == NULL || other_vehicle->First() == v || !other_vehicle->First()->current_order.IsType(OT_WAIT_COUPLE)) {
		other_vehicle = FindWaitingTrainAhead(v);
	}

	if (other_vehicle == NULL) return NULL;
	if (other_vehicle->First()->index == v->index) return NULL;
	/* Check the order of the train, not of whichever of its vehicles we ran into. */
	if (!other_vehicle->First()->current_order.IsType(OT_WAIT_COUPLE)) return NULL;
	Train *u = Train::From(other_vehicle)->First();
	if (!TrainFitStation(u)) return NULL;
	if (!IsCoupleTarget(v, u)) return NULL;

	DirDiff dir_diff = DirDifference(v->direction, u->direction);
	reverse = dir_diff == DIRDIFF_SAME || dir_diff == DIRDIFF_45RIGHT || dir_diff == DIRDIFF_45LEFT;

	Train *z;
	if (reverse) {
		z = u->Last();
	} else {
		z = u;
	}
	int x_diff = abs(v->x_pos - z->x_pos);
	int y_diff = abs(v->y_pos - z->y_pos);

	int diff = max(x_diff, y_diff);

	uint8 v_length = v->gcache.cached_veh_length;
	uint8 u_length = reverse ? u->Last()->gcache.cached_veh_length : u->gcache.cached_veh_length;
	
	if (diff == ((v_length + 1) / 2 + (u_length + 1) / 2)) {
		return u;
	}

	return NULL;
}

static bool TrainCoupleHandler(Train *v)
{
	bool reverse;
	Train *u = GetCouplePosition(v, reverse);
	if (u == NULL) return false;
	Couple(v, u, reverse);
	return true;
}

/**
 * Execute an #OT_REVERSE order: turn the train around where it stands
 * and continue with the next order.
 * @param v Front of the train; its current order is the reverse order.
 * @return The front of the train after turning around.
 */
static Train *ExecuteReverseOrder(Train *v)
{
	assert(v->current_order.IsType(OT_REVERSE));
	bool run_around = v->current_order.GetReverseType() == ORT_RUN_AROUND;

	/* The order is executed right after the previous one finished,
	 * usually when leaving a station, so the train hardly moves. */
	v->cur_speed = 0;
	v->subspeed = 0;
	ClrBit(v->flags, VRF_REVERSING);
	ClrBit(v->flags, VRF_LEAVING_STATION);
	v->current_order.Free();

	/* Move on to the next order *before* turning around: turning around
	 * reserves a path, and without a destination that path would lead to the
	 * nearest safe tile, often a depot, which the train then drove through. */
	UpdateVehicleTimetable(v, true);
	v->IncrementRealOrderIndex();
	ProcessOrders(v);

	Train *front = ReverseTrainDirection(v, run_around);

	SetWindowDirty(WC_VEHICLE_VIEW, front->index);
	SetWindowWidgetDirty(WC_VEHICLE_VIEW, front->index, WID_VV_START_STOP);
	return front;
}

/**
 * Is the order before the current one a stop at the given station?
 * Turn-around and decouple orders in between are skipped.
 * @param v The train.
 * @param station The station.
 * @return true if the previous real order stops at \a station, and is not the current order itself.
 */
static bool PreviousOrderStopsAt(const Train *v, StationID station)
{
	int num = v->GetNumOrders();
	if (num < 2) return false;

	int index = v->cur_real_order_index;
	for (int i = 0; i < num; i++) {
		index = (index + num - 1) % num;
		if (index == v->cur_real_order_index) return false;

		const Order *o = v->GetOrder(index);
		if (o->IsType(OT_REVERSE) || o->IsType(OT_DECOUPLE) || o->IsType(OT_IMPLICIT) || o->IsType(OT_WAIT_DECOUPLE) || o->IsType(OT_WAIT_TIME)) continue;

		return o->IsType(OT_GOTO_STATION) && o->GetDestination() == station &&
				(o->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) == 0;
	}
	return false;
}

/**
 * When the current order is a stop at the station the train is still standing
 * in (for example 'go to A', 'turn around', 'go to A'), stop there right away
 * instead of driving off and coming back.
 * @param v Front of the train.
 * @return true if the train started its stop at the station.
 */
static bool TryStopAtCurrentStation(Train *v)
{
	if (!v->current_order.IsType(OT_GOTO_STATION)) return false;
	if (v->cur_speed != 0) return false;
	if (v->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) return false;

	/* Note: last_station_visited is no help here, it was already cleared
	 * when this order was set (see Train::GetOrderStationLocation). */
	StationID station = v->current_order.GetDestination();

	const Train *last = v->Last();
	bool front_in = IsRailStationTile(v->tile) && GetStationIndex(v->tile) == station;
	bool last_in = IsRailStationTile(last->tile) && GetStationIndex(last->tile) == station;
	if (!front_in && !last_in) return false;

	/* A train without power can not drive in, so it would never arrive. */
	if (v->gcache.cached_power != 0 && !PreviousOrderStopsAt(v, station)) return false;

	ClrBit(v->flags, VRF_LEAVING_STATION);
	TrainEnterStation(v, station);
	return true;
}

/** Find a vehicle of another (not crashed) train. */
static Vehicle *OtherTrainEnum(Vehicle *v, void *data)
{
	const Train *self = (const Train *)data;
	if (v->type != VEH_TRAIN || (v->vehstatus & VS_CRASHED)) return NULL;
	return v->First() == self ? NULL : v;
}

/**
 * Is there a vehicle of another train anywhere on the platform \a tile belongs to?
 * @param self The train asking.
 * @param tile A rail station tile of the platform.
 * @return true if another train stands (or drives) on the platform.
 */
static bool OtherTrainOnPlatform(const Train *self, TileIndex tile)
{
	if (HasVehicleOnPos(tile, (void *)self, &OtherTrainEnum)) return true;
	TileIndexDiff delta = TileOffsByDiagDir(AxisToDiagDir(GetRailStationAxis(tile)));
	for (TileIndex t = tile + delta; IsCompatibleTrainStationTile(t, tile); t += delta) {
		if (HasVehicleOnPos(t, (void *)self, &OtherTrainEnum)) return true;
	}
	for (TileIndex t = tile - delta; IsCompatibleTrainStationTile(t, tile); t -= delta) {
		if (HasVehicleOnPos(t, (void *)self, &OtherTrainEnum)) return true;
	}
	return false;
}

/**
 * Execute a 'wait for decouple' order. The own orders of a coupled group stay
 * at it (see #AdvanceSavedPosition), so after decoupling with "own orders" the
 * part continues here. A train standing here goes on with the next order; when
 * that is the station it is standing in, it stops (or sorts) there right away,
 * although it was the last station visited, but only once no other train
 * (e.g. the pusher just decoupled) is on that platform any more.
 * @param v Front of the train; its current order is the 'wait for decouple'.
 */
static void ExecuteWaitDecoupleOrder(Train *v)
{
	assert(v->current_order.IsType(OT_WAIT_DECOUPLE));

	/* Is the next order a stop at the station the train stands in? */
	const Order *next = NULL;
	int num = v->GetNumOrders();
	for (int i = 1; i <= num; i++) {
		const Order *o = v->GetOrder((v->cur_real_order_index + i) % num);
		if (o == NULL || o->IsType(OT_IMPLICIT)) continue;
		next = o;
		break;
	}
	TileIndex platform = INVALID_TILE;
	if (next != NULL && next->IsType(OT_GOTO_STATION) && v->cur_speed == 0 &&
			(next->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) == 0) {
		StationID station = next->GetDestination();
		const Train *last = v->Last();
		if (IsRailStationTile(v->tile) && GetStationIndex(v->tile) == station) {
			platform = v->tile;
		} else if (IsRailStationTile(last->tile) && GetStationIndex(last->tile) == station) {
			platform = last->tile;
		}
	}

	/* Stop (or sort) only once no other train, e.g. the pusher just
	 * decoupled, is on the platform any more; until then keep waiting here. */
	if (platform != INVALID_TILE && OtherTrainOnPlatform(v, platform)) return;

	v->current_order.Free();
	UpdateVehicleTimetable(v, true);
	v->IncrementRealOrderIndex();
	ProcessOrders(v);

	if (platform == INVALID_TILE || !v->current_order.IsType(OT_GOTO_STATION)) return;
	StationID station = v->current_order.GetDestination();
	if (GetStationIndex(platform) != station) return;

	ClrBit(v->flags, VRF_LEAVING_STATION);
	TrainEnterStation(v, station);
}

/**
 * Execute a 'wait' order: the train stands where it is for the given number
 * of days (counted from when the order became current), then goes on with
 * the next order.
 * @param v Front of the train; its current order is the 'wait'.
 */
static void ExecuteWaitTimeOrder(Train *v)
{
	assert(v->current_order.IsType(OT_WAIT_TIME));

	if (v->current_order_time < v->current_order.GetWaitTimeDays() * DAY_TICKS) {
		v->cur_speed = 0;
		v->subspeed = 0;
		return;
	}

	v->current_order.Free();
	UpdateVehicleTimetable(v, true);
	v->IncrementRealOrderIndex();
	ProcessOrders(v);
	SetWindowDirty(WC_VEHICLE_VIEW, v->index);
}

/** Data for #TrainBlockingEnum. */
struct TrainBlockingData {
	const Train *self; ///< The train that wants to move.
	int dx, dy;        ///< Direction it is heading.
	bool blocked;      ///< Found a train right in front.
};

/** Find a vehicle of another train right in front of the front of a train. */
static Vehicle *TrainBlockingEnum(Vehicle *v, void *data)
{
	TrainBlockingData *d = (TrainBlockingData *)data;
	if (v->type != VEH_TRAIN || (v->vehstatus & VS_CRASHED)) return NULL;
	if (Train::From(v)->track == TRACK_BIT_DEPOT) return NULL;
	if (Train::From(v)->First() == d->self) return NULL;
	if (abs(v->z_pos - d->self->z_pos) > 5) return NULL; // bridge above / below
	/* A train going to couple may come close to the train it couples. */
	if (IsCoupleTarget(d->self, Train::From(v)->First())) return NULL;

	int rx = v->x_pos - d->self->x_pos;
	int ry = v->y_pos - d->self->y_pos;
	int along = rx * d->dx + ry * d->dy;
	int across = abs(rx * d->dy - ry * d->dx);
	if (along <= 0 || across > 3) return NULL;

	/* Close enough that moving on would touch it (with a small margin). */
	int touch = (Train::From(v)->gcache.cached_veh_length + 1) / 2 + (d->self->gcache.cached_veh_length + 1) / 2;
	if (along > touch + 2) return NULL;

	d->blocked = true;
	return v;
}

/**
 * Is another train standing (or moving) right in front of this train?
 * @param v The train.
 * @return true if moving on would run into it.
 */
static bool IsTrainBlockedAhead(const Train *v)
{
	if (v->track == TRACK_BIT_DEPOT || v->track == TRACK_BIT_WORMHOLE) return false;

	static const int8 dir_dx[DIR_END] = { -1, -1, -1,  0,  1,  1,  1,  0 };
	static const int8 dir_dy[DIR_END] = { -1,  0,  1,  1,  1,  0, -1, -1 };

	TrainBlockingData d;
	d.self = v;
	d.dx = dir_dx[v->direction];
	d.dy = dir_dy[v->direction];
	d.blocked = false;

	FindVehicleOnPosXY(v->x_pos, v->y_pos, &d, &TrainBlockingEnum);
	return d.blocked;
}

/** Data for #OtherTrainOnTrackEnum. */
struct OtherTrainOnTrackData {
	const Train *self; ///< The train that wants to start.
	TrackBits track;   ///< The track to look at.
};

/** Find a vehicle of another (not crashed) train on a given track. */
static Vehicle *OtherTrainOnTrackEnum(Vehicle *v, void *data)
{
	const OtherTrainOnTrackData *d = (const OtherTrainOnTrackData *)data;
	if (v->type != VEH_TRAIN || (v->vehstatus & VS_CRASHED)) return NULL;
	const Train *t = Train::From(v);
	if (t->First() == d->self) return NULL;
	if ((t->track & d->track) == 0 && t->track != TRACK_BIT_WORMHOLE) return NULL;
	if (IsCoupleTarget(d->self, t->First())) return NULL;
	return v;
}

/**
 * A train led by its locomotive that just sorted in a shunting yard turns
 * around by running around (the locomotive goes to the other end), not by
 * flipping the whole train, which would leave it pushed.
 * @param v Front of the train, about to turn around.
 * @return true to run around.
 */
static bool RunAroundInYard(const Train *v)
{
	if (!v->IsEngine() || v->Next() == NULL || !IsRailStationTile(v->tile)) return false;
	StationID station = GetStationIndex(v->tile);
	const Station *st = Station::GetIfValid(station);
	if (st == NULL || FindYardDepot(st, v) == INVALID_TILE) return false;

	/* Sorted here: a sort decouple order right after the stop at this station, before the current order. */
	int num = v->GetNumOrders();
	if (num < 2) return false;
	VehicleOrderID i = v->cur_real_order_index;
	/* Still at the stop itself, with the sort order next. */
	const Order *cur = v->GetOrder(i);
	const Order *next = v->GetOrder((i + 1) % num);
	if (cur != NULL && next != NULL && cur->IsType(OT_GOTO_STATION) && cur->GetDestination() == station &&
			next->IsType(OT_DECOUPLE) && next->GetDecoupleSort()) return true;
	for (int k = 0; k < 4; k++) {
		i = (i == 0) ? num - 1 : i - 1;
		const Order *o = v->GetOrder(i);
		if (o == NULL) return false;
		if (o->IsType(OT_IMPLICIT)) continue;
		if (o->IsType(OT_DECOUPLE)) {
			if (!o->GetDecoupleSort()) return false;
			VehicleOrderID j = (i == 0) ? num - 1 : i - 1;
			const Order *prev = v->GetOrder(j);
			return prev != NULL && prev->IsType(OT_GOTO_STATION) && prev->GetDestination() == station;
		}
		if (!o->IsType(OT_REVERSE)) return false;
	}
	return false;
}

/**
 * Is there another train on the track between this train and the next signal
 * in front of it? Used before starting, so the second part of a decoupled
 * train waits until the first part has passed the next signal.
 * At a junction the reserved way is followed; when that is not clear, the
 * search stops there (the short range check still prevents running into a train).
 * @param v The train.
 * @return true if another train is in the way.
 */
static bool IsOtherTrainBeforeNextSignal(const Train *v)
{
	if (v->track == TRACK_BIT_DEPOT || v->track == TRACK_BIT_WORMHOLE) return false;

	TileIndex tile = v->tile;
	Trackdir td = v->GetVehicleTrackdir();
	if (!IsValidTrackdir(td)) return false;
	if (IsTileType(tile, MP_RAILWAY) && HasSignalOnTrackdir(tile, td)) return false;

	OtherTrainOnTrackData d;
	d.self = v;

	CFollowTrackRail ft(v, GetRailTypeInfo(v->railtype)->compatible_railtypes);
	for (int i = 0; i < 32; i++) {
		if (!ft.Follow(tile, td)) return false;

		/* The follower jumps over station platforms; look at the skipped tiles too. */
		if (ft.m_is_station && ft.m_tiles_skipped > 0) {
			d.track = TrackToTrackBits(TrackdirToTrack(td));
			TileIndexDiff diff = TileOffsByDiagDir(ft.m_exitdir);
			for (TileIndex t = tile + diff; t != ft.m_new_tile; t += diff) {
				if (HasVehicleOnPos(t, &d, &OtherTrainOnTrackEnum)) return true;
			}
		}
		tile = ft.m_new_tile;

		TrackdirBits bits = ft.m_new_td_bits;
		if (KillFirstBit(bits) != TRACKDIR_BIT_NONE) {
			/* A junction: only go on along the reserved way. */
			bits &= TrackBitsToTrackdirBits(GetReservedTrackbits(tile));
			if (bits == TRACKDIR_BIT_NONE || KillFirstBit(bits) != TRACKDIR_BIT_NONE) return false;
		}
		td = FindFirstTrackdir(bits);
		if (!IsValidTrackdir(td)) return false;

		d.track = TrackToTrackBits(TrackdirToTrack(td));
		if (HasVehicleOnPos(tile, &d, &OtherTrainOnTrackEnum)) return true;
		if (IsTileType(ft.m_new_tile, MP_TUNNELBRIDGE) && HasVehicleOnPos(GetOtherTunnelBridgeEnd(tile), &d, &OtherTrainOnTrackEnum)) return true;

		/* Reached the next signal for our direction: beyond it the signal decides. */
		if (IsTileType(tile, MP_RAILWAY) && HasSignalOnTrackdir(tile, td)) return false;
	}
	return false;
}

static bool TrainLocoHandler(Train *v, bool mode)
{
	/* train has crashed? */
	if (v->vehstatus & VS_CRASHED) {
		return mode ? true : HandleCrashedTrain(v); // 'this' can be deleted here
	}

	if (v->force_proceed != TFP_NONE) {
		ClrBit(v->flags, VRF_TRAIN_STUCK);
		SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
	}

	/* train is broken down? */
	if (v->HandleBreakdown()) return true;

	/* Shunting yard: finish sorting now that the train stands in the platform. */
	if (HasBit(v->flags, VRF_YARD_SORT_PENDING) && !mode) FinishSortTrainInYard(v);
	if (HasBit(v->flags, VRF_YARD_WAITING) && !mode) HandleYardWaiting(v);
	if (HasBit(v->flags, VRF_YARD_IN_DEPOT)) {
		/* Waiting in the yard depot for load: look about once a day, or when started by the player. */
		if (!mode && (v->current_order_time % DAY_TICKS == 0 || !(v->vehstatus & VS_STOPPED))) TryReleaseFromYardDepot(v);
		if (HasBit(v->flags, VRF_YARD_IN_DEPOT)) return true;
	}

	/* Go to couple with a time limit: the time only runs while the train waits
	 * without a train to couple to ('stuck'). While it drives (to a waiting
	 * train or anywhere else) the time is reset, so when it loses its target
	 * it starts again from zero. Nothing to couple in time: next order. */
	if (!mode && v->current_order.IsType(OT_GOTO_COUPLE) && v->current_order.GetCoupleMaxWait() > 0 &&
			!HasBit(v->flags, VRF_TRAIN_STUCK)) {
		v->current_order_time = 0;
	}
	if (!mode && v->current_order.IsType(OT_GOTO_COUPLE) && v->current_order.GetCoupleMaxWait() > 0 && HasBit(v->flags, VRF_TRAIN_STUCK) &&
			v->current_order_time >= (uint)v->current_order.GetCoupleMaxWait() * DAY_TICKS && v->GetNumOrders() > 1) {
		if (!HasBit(v->flags, VRF_TRAIN_STUCK)) FreeTrainTrackReservation(v);
		ClrBit(v->flags, VRF_TRAIN_STUCK);
		v->wait_counter = 0;
		VehicleOrderID next = v->cur_real_order_index + 1;
		if (next >= v->GetNumOrders()) next = 0;
		v->cur_implicit_order_index = v->cur_real_order_index = next;
		v->UpdateRealOrderIndex();
		v->current_order.Free();
		ProcessOrders(v);
		InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
		SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
	}

	if (HasBit(v->flags, VRF_REVERSING) && v->cur_speed == 0) {
		if (!mode) return true;
		ReverseTrainDirection(v, RunAroundInYard(v));
		return true;
	}

	/* exit if train is stopped */
	if ((v->vehstatus & VS_STOPPED) && v->cur_speed == 0) return true;

	bool valid_order = !v->current_order.IsType(OT_NOTHING) && v->current_order.GetType() != OT_CONDITIONAL;
	bool may_reverse = ProcessOrders(v);

	/* 'Turn around' order: do it right where we are. The front changes
	 * with the push style, so stop handling this vehicle for this tick. */
	if (v->current_order.IsType(OT_REVERSE)) {
		ExecuteReverseOrder(v);
		return true;
	}

	/* 'Wait for decouple': go on with the next order (the front may change when it sorts). */
	if (v->current_order.IsType(OT_WAIT_DECOUPLE)) {
		ExecuteWaitDecoupleOrder(v);
		return true;
	}

	/* 'Wait': stand here for the given days, then go on with the next order. */
	if (v->current_order.IsType(OT_WAIT_TIME)) {
		ExecuteWaitTimeOrder(v);
		return true;
	}

	/* Next order is the station we are standing in: stop there right away. */
	if (TryStopAtCurrentStation(v)) return true;

	if (may_reverse && CheckReverseTrain(v)) {
		v->wait_counter = 0;
		v->cur_speed = 0;
		v->subspeed = 0;
		ClrBit(v->flags, VRF_LEAVING_STATION);
		SetBit(v->flags, VRF_REVERSING);
		return true;
	} else if (HasBit(v->flags, VRF_LEAVING_STATION)) {
		/* Try to reserve a path when leaving the station as we
		 * might not be marked as wanting a reservation, e.g.
		 * when an overlength train gets turned around in a station. */
		DiagDirection dir = TrainExitDir(v->direction, v->track);
		if (IsRailDepotTile(v->tile) || IsTileType(v->tile, MP_TUNNELBRIDGE)) dir = INVALID_DIAGDIR;

		if (UpdateSignalsOnSegment(v->tile, dir, v->owner) == SIGSEG_PBS || _settings_game.pf.reserve_paths) {
			TryPathReserve(v, true, true);
		}
		ClrBit(v->flags, VRF_LEAVING_STATION);
	}

	v->HandleLoading(mode);

	if (v->current_order.IsType(OT_LOADING)) return true;
	if (v->current_order.IsType(OT_WAIT_COUPLE)) {
		if (v->cur_speed > 0) {
			v->cur_speed = 0;
			v->subspeed = 0;
		}
		return true;
	}

	if (CheckTrainStayInDepot(v)) return true;

	if (!mode) v->ShowVisualEffect();

	/* We had no order but have an order now, do look ahead. */
	if (!valid_order && !v->current_order.IsType(OT_NOTHING)) {
		CheckNextTrainTile(v);
	}

	/* Handle stuck trains. */
	if (!mode && HasBit(v->flags, VRF_TRAIN_STUCK)) {
		++v->wait_counter;

		/* Should we try reversing this tick if still stuck? */
		bool turn_around = v->wait_counter % (_settings_game.pf.wait_for_pbs_path * DAY_TICKS) == 0 && _settings_game.pf.reverse_at_signals;

		if (!turn_around && v->wait_counter % _settings_game.pf.path_backoff_interval != 0 && v->force_proceed == TFP_NONE) return true;
		if (!TryPathReserve(v)) {
			/* Still stuck. */
			if (turn_around) {
				SetBit(v->flags, VRF_REVERSING);
				return true;
			}

			if (HasBit(v->flags, VRF_TRAIN_STUCK) && v->wait_counter > 2 * _settings_game.pf.wait_for_pbs_path * DAY_TICKS) {
				/* Show message to player. */
				if (_settings_client.gui.lost_vehicle_warn && v->owner == _local_company) {
					SetDParam(0, v->index);
					AddVehicleAdviceNewsItem(STR_NEWS_TRAIN_IS_STUCK, v->index);
				}
				v->wait_counter = 0;
			}
			/* Exit if force proceed not pressed, else reset stuck flag anyway. */
			if (v->force_proceed == TFP_NONE) return true;
			ClrBit(v->flags, VRF_TRAIN_STUCK);
			v->wait_counter = 0;
			SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
		}
	}

	if (v->current_order.IsType(OT_LEAVESTATION)) {
		v->current_order.Free();
		SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
		return true;
	}

	/* Never drive into a train standing right in front of us; this happens
	 * with the parts of a just decoupled train, which no signal separates.
	 * Before starting, also wait until the way to the next signal is free.
	 * A train going to couple must get close. */
	if (IsTrainBlockedAhead(v) || (v->cur_speed == 0 && IsRailStationTile(v->tile) && IsOtherTrainBeforeNextSignal(v))) {
		v->cur_speed = 0;
		v->subspeed = 0;
		v->SetLastSpeed();
		return true;
	}

	int j = v->UpdateSpeed();
	
	/* we need to invalidate the widget if we are stopping from 'Stopping 0 km/h' to 'Stopped' */
	if (v->cur_speed == 0 && (v->vehstatus & VS_STOPPED)) {
		/* If we manually stopped, we're not force-proceeding anymore. */
		v->force_proceed = TFP_NONE;
		SetWindowDirty(WC_VEHICLE_VIEW, v->index);
	}

	int adv_spd = v->GetAdvanceDistance();
	if (j < adv_spd) {
		/* if the vehicle has speed 0, update the last_speed field. */
		if (v->cur_speed == 0) v->SetLastSpeed();
	} else {
		TrainCheckIfLineEnds(v);
		/* Loop until the train has finished moving. */
		for (;;) {
			j -= adv_spd;
			TrainController(v, NULL);
			/* Couple now? */
			if (v->current_order.IsType(OT_GOTO_COUPLE)) {
				if (TrainCoupleHandler(v)) {
					v->cur_speed = 0;
					v->progress = 0;
					break;
				}
			}
			/* Don't continue to move if the train crashed. */
			if (CheckTrainCollision(v)) break;
			/* Determine distance to next map position */
			adv_spd = v->GetAdvanceDistance();

			/* No more moving this tick */
			if (j < adv_spd || v->cur_speed == 0) break;

			OrderType order_type = v->current_order.GetType();
			/* Do not skip waypoints (incl. 'via' stations) when passing through at full speed. */
			if ((order_type == OT_GOTO_WAYPOINT || order_type == OT_GOTO_STATION) &&
						(v->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) &&
						IsTileType(v->tile, MP_STATION) &&
						v->current_order.GetDestination() == GetStationIndex(v->tile)) {
				ProcessOrders(v);
			}
		}
		v->SetLastSpeed();
	}

	for (Train *u = v; u != NULL; u = u->Next()) {
		if ((u->vehstatus & VS_HIDDEN) != 0) continue;

		u->UpdateViewport(false, false);
	}

	if (v->progress == 0) v->progress = j; // Save unused spd for next time, if TrainController didn't set progress

	return true;
}

/**
 * Get running cost for the train consist.
 * @return Yearly running costs.
 */
Money Train::GetRunningCost() const
{
	Money cost = 0;
	const Train *v = this;

	do {
		const Engine *e = v->GetEngine();
		if (e->u.rail.running_cost_class == INVALID_PRICE) continue;

		uint cost_factor = GetVehicleProperty(v, PROP_TRAIN_RUNNING_COST_FACTOR, e->u.rail.running_cost);
		if (cost_factor == 0) continue;

		/* Halve running cost for multiheaded parts */
		if (v->IsMultiheaded()) cost_factor /= 2;

		cost += GetPrice(e->u.rail.running_cost_class, cost_factor, e->GetGRF());
	} while ((v = v->GetNextVehicle()) != NULL);

	return cost;
}

/**
 * Update train vehicle data for a tick.
 * @return True if the vehicle still exists, false if it has ceased to exist (front of consists only).
 */
bool Train::Tick()
{
	this->tick_counter++;

	if (this->IsPrimaryVehicle()) {
		if (!(this->vehstatus & VS_STOPPED) || this->cur_speed > 0) this->running_ticks++;
		if (this->cur_speed > 0 && !this->IsEngine()) this->pushed_moved = true;

		this->current_order_time++;

		if (!TrainLocoHandler(this, false)) return false;

		/* We might change chain order during coupling or reversing */
		if (!this->IsPrimaryVehicle()) return true;
		return TrainLocoHandler(this, true);
	} else if (this->IsFreeWagon() && (this->vehstatus & VS_CRASHED)) {
		/* Delete flooded standalone wagon chain */
		if (++this->crash_anim_pos >= 4400) {
			delete this;
			return false;
		}
	}

	return true;
}

/**
 * Check whether a train needs service, and if so, find a depot or service it.
 * @return v %Train to check.
 */
static void CheckIfTrainNeedsService(Train *v)
{
	if (Company::Get(v->owner)->settings.vehicle.servint_trains == 0 || !v->NeedsAutomaticServicing()) return;
	if (v->IsChainInDepot()) {
		VehicleServiceInDepot(v);
		return;
	}

	uint max_penalty;
	switch (_settings_game.pf.pathfinder_for_trains) {
		case VPF_NPF:  max_penalty = _settings_game.pf.npf.maximum_go_to_depot_penalty;  break;
		case VPF_YAPF: max_penalty = _settings_game.pf.yapf.maximum_go_to_depot_penalty; break;
		default: NOT_REACHED();
	}

	FindDepotData tfdd = FindClosestTrainDepot(v, max_penalty);
	/* Only go to the depot if it is not too far out of our way. */
	if (tfdd.best_length == UINT_MAX || tfdd.best_length > max_penalty) {
		if (v->current_order.IsType(OT_GOTO_DEPOT)) {
			/* If we were already heading for a depot but it has
			 * suddenly moved farther away, we continue our normal
			 * schedule? */
			v->current_order.MakeDummy();
			SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
		}
		return;
	}

	DepotID depot = GetDepotIndex(tfdd.tile);

	if (v->current_order.IsType(OT_GOTO_DEPOT) &&
			v->current_order.GetDestination() != depot &&
			!Chance16(3, 16)) {
		return;
	}

	SetBit(v->gv_flags, GVF_SUPPRESS_IMPLICIT_ORDERS);
	v->current_order.MakeGoToDepot(depot, ODTFB_SERVICE);
	v->dest_tile = tfdd.tile;
	SetWindowWidgetDirty(WC_VEHICLE_VIEW, v->index, WID_VV_START_STOP);
}

/** Update day counters of the train vehicle. */
/**
 * Daily check of a train running pushed (a wagon in front, a locomotive somewhere behind).
 * Only days on which it moved count; a locomotive in front starts the count again.
 * @param v Front of the train.
 */
static void CheckPushedTrain(Train *v)
{
	bool pushed = !v->IsEngine();
	if (pushed) {
		pushed = false;
		for (const Train *u = v->Next(); u != NULL; u = u->Next()) {
			if (u->IsEngine()) {
				pushed = true;
				break;
			}
		}
	}
	if (!pushed) {
		v->pushed_days = 0;
		v->pushed_warned = false;
		v->pushed_moved = false;
		return;
	}
	if (v->pushed_moved && v->pushed_days < UINT16_MAX) v->pushed_days++;
	v->pushed_moved = false;

	uint16 limit = _settings_client.gui.pushed_train_warn_days;
	if (limit == 0 || v->pushed_warned || v->pushed_days < limit || v->owner != _local_company) return;
	v->pushed_warned = true;
	SetDParam(0, v->index);
	SetDParam(1, v->pushed_days);
	AddVehicleAdviceNewsItem(STR_NEWS_TRAIN_IS_PUSHED, v->index);
}

void Train::OnNewDay()
{
	AgeVehicle(this);

	if ((++this->day_counter & 7) == 0) DecreaseVehicleValue(this);

	if (this->IsPrimaryVehicle()) {
		CheckPushedTrain(this);

		CheckVehicleBreakdown(this);

		CheckIfTrainNeedsService(this);

		CheckOrders(this);

		/* update destination */
		if (this->current_order.IsType(OT_GOTO_STATION)) {
			TileIndex tile = Station::Get(this->current_order.GetDestination())->train_station.tile;
			if (tile != INVALID_TILE) this->dest_tile = tile;
		}

		if (this->running_ticks != 0) {
			/* running costs */
			CommandCost cost(EXPENSES_TRAIN_RUN, this->GetRunningCost() * this->running_ticks / (DAYS_IN_YEAR  * DAY_TICKS));

			this->profit_this_year -= cost.GetCost();
			this->running_ticks = 0;

			SubtractMoneyFromCompanyFract(this->owner, cost);

			SetWindowDirty(WC_VEHICLE_DETAILS, this->index);
			SetWindowClassesDirty(WC_TRAINS_LIST);
		}
	}
}

/**
 * Get the tracks of the train vehicle.
 * @return Current tracks of the vehicle.
 */
Trackdir Train::GetVehicleTrackdir() const
{
	if (this->vehstatus & VS_CRASHED) return INVALID_TRACKDIR;

	if (this->track == TRACK_BIT_DEPOT) {
		/* We'll assume the train is facing outwards */
		return DiagDirToDiagTrackdir(GetRailDepotDirection(this->tile)); // Train in depot
	}

	if (this->track == TRACK_BIT_WORMHOLE) {
		/* train in tunnel or on bridge, so just use his direction and assume a diagonal track */
		return DiagDirToDiagTrackdir(DirToDiagDir(this->direction));
	}

	return TrackDirectionToTrackdir(FindFirstTrack(this->track), this->direction);
}
