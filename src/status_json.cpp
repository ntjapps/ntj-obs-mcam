#include <obs-module.h>

#include "phone_client.hpp"

namespace mcam {

static RawValue read_item(obs_data_t *data, const char *key)
{
	RawValue v;
	obs_data_item_t *item = obs_data_item_byname(data, key);
	if (!item)
		return v;

	switch (obs_data_item_gettype(item)) {
	case OBS_DATA_NULL:
		v.type = RawValue::Type::Null;
		break;
	case OBS_DATA_STRING:
		v.type = RawValue::Type::String;
		v.s = obs_data_item_get_string(item);
		break;
	case OBS_DATA_NUMBER:
		if (obs_data_item_numtype(item) == OBS_DATA_NUM_INT) {
			v.type = RawValue::Type::Int;
			v.i = obs_data_item_get_int(item);
		} else {
			v.type = RawValue::Type::Double;
			v.d = obs_data_item_get_double(item);
		}
		break;
	case OBS_DATA_BOOLEAN:
		v.type = RawValue::Type::Bool;
		v.b = obs_data_item_get_bool(item);
		break;
	case OBS_DATA_OBJECT:
		v.type = RawValue::Type::Object;
		break;
	default:
		v.type = RawValue::Type::Other;
		break;
	}
	obs_data_item_release(&item);
	return v;
}

static obs_data_t *read_object(obs_data_t *data, const char *key)
{
	obs_data_item_t *item = obs_data_item_byname(data, key);
	if (!item)
		return nullptr;
	obs_data_t *obj = nullptr;
	if (obs_data_item_gettype(item) == OBS_DATA_OBJECT)
		obj = obs_data_item_get_obj(item);
	obs_data_item_release(&item);
	return obj;
}

ValidationResult parse_status_json(const std::string &body)
{
	ValidationResult bad;
	bad.failure = Failure::Invalid;

	// Skip what is plainly not JSON (an HTML error page, say) so libobs does not log it.
	size_t first = body.find_first_not_of(" \t\r\n");
	if (first == std::string::npos || body[first] != '{')
		return bad;

	obs_data_t *data = obs_data_create_from_json(body.c_str());
	if (!data)
		return bad;

	RawStatus raw;
	raw.app = read_item(data, "app");
	raw.api = read_item(data, "api");
	raw.id = read_item(data, "id");
	raw.name = read_item(data, "name");
	raw.live = read_item(data, "live");
	raw.protocol = read_item(data, "protocol");
	raw.width = read_item(data, "width");
	raw.height = read_item(data, "height");
	raw.fps = read_item(data, "fps");
	raw.codec = read_item(data, "codec");

	raw.srt = read_item(data, "srt");
	if (obs_data_t *srt = read_object(data, "srt")) {
		raw.srt_latency_ms = read_item(srt, "latencyMs");
		raw.srt_to_you = read_item(srt, "toYou");
		obs_data_release(srt);
	}
	raw.ndi = read_item(data, "ndi");
	if (obs_data_t *ndi = read_object(data, "ndi")) {
		raw.ndi_source = read_item(ndi, "source");
		obs_data_release(ndi);
	}
	obs_data_release(data);

	return validate_status(raw);
}

} // namespace mcam
