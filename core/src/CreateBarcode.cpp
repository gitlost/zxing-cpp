/*
* Copyright 2024 Axel Waggershauser
* Copyright 2025 gitlost
*/
// SPDX-License-Identifier: Apache-2.0

#include "CreateBarcode.h"

#include "BarcodeData.h"
#include "BitMatrix.h"
#include "ByteArray.h"
#include "DecoderResult.h"
#include "DetectorResult.h"
#include "JSON.h"
#include "Log.h"
#include "Version.h"
#include "ZXAlgorithms.h"

#ifdef ZXING_READERS
#include "ReadBarcode.h"
#endif

#ifdef ZXING_USE_ZINT
#include "ECI.h"
#include "TextEncoder.h"
#include "qrcode/QRVersion.h"
#include <zint.h>
#else
#include "MultiFormatWriter.h"
#endif // ZXING_USE_ZINT

#include <charconv>
#include <optional>

using namespace std::literals;

namespace ZXing {

struct CreatorOptions::Data
{
	BarcodeFormat format;
	std::string options;

	// symbol size (qrcode, datamatrix, etc), map from I, 'WxH'
	// structured_append (idx, cnt, ID)

	mutable unique_zint_symbol zint;

#ifndef __cpp_aggregate_paren_init // make XCode 14.x happy
	Data(BarcodeFormat format, std::string options) : format(format), options(std::move(options)) {}
#endif
};

// TODO: check return type
#define ZX_PROPERTY(TYPE, NAME) \
	const TYPE& CreatorOptions::NAME() const noexcept { return d->NAME; } \
	CreatorOptions& CreatorOptions::NAME(TYPE v)& { return d->NAME = std::move(v), d->zint.reset(), *this; } \
	CreatorOptions&& CreatorOptions::NAME(TYPE v)&& { return d->NAME = std::move(v), d->zint.reset(), std::move(*this); }

ZX_PROPERTY(BarcodeFormat, format)
ZX_PROPERTY(std::string, options)

#undef ZX_PROPERTY

#define ZX_RO_PROPERTY(TYPE, NAME) \
	std::optional<TYPE> CreatorOptions::NAME() const { return JsonGet<TYPE>(d->options, #NAME); }

ZX_RO_PROPERTY(std::string, ecLevel);
ZX_RO_PROPERTY(std::string, eci);
ZX_RO_PROPERTY(bool, gs1);
ZX_RO_PROPERTY(bool, readerInit);
ZX_RO_PROPERTY(bool, forceSquare);
ZX_RO_PROPERTY(bool, addQuietZones);
ZX_RO_PROPERTY(bool, tryCode39ExtendedMode);
ZX_RO_PROPERTY(bool, debug);
ZX_RO_PROPERTY(bool, extraEscapeMode);
ZX_RO_PROPERTY(int, columns);
ZX_RO_PROPERTY(int, rows);
ZX_RO_PROPERTY(int, version);
ZX_RO_PROPERTY(int, dataMask);
ZX_RO_PROPERTY(int, margin);
ZX_RO_PROPERTY(int, rotate);
ZX_RO_PROPERTY(float, height);

#undef ZX_RO_PROPERTY

CreatorOptions::CreatorOptions(BarcodeFormat format, std::string options) : d(std::make_unique<Data>(format, std::move(options))) {}
CreatorOptions::~CreatorOptions() = default;
CreatorOptions::CreatorOptions(CreatorOptions&&) noexcept = default;
CreatorOptions& CreatorOptions::operator=(CreatorOptions&&) noexcept = default;

inline bool IsAscii(ByteView bv)
{
	return std::all_of(bv.begin(), bv.end(), IsAscii<uint8_t>);
}

#ifdef ZXING_WRITERS
#ifdef ZXING_USE_ZINT

static int ParseECLevel(int symbology, std::string_view s)
{
	constexpr std::string_view EC_LABELS_QR[4] = {"L", "M", "Q", "H"};
	int res = 0;

	// Convert L/M/Q/H to Zint 1-4
	if (Contains({BARCODE_QRCODE, BARCODE_MICROQR, BARCODE_RMQR}, symbology))
		if ((res = IndexOf(EC_LABELS_QR, s)) != -1)
			return res + 1;

	if (std::from_chars(s.data(), s.data() + s.size() - (s.back() == '%'), res).ec != std::errc{})
		throw std::invalid_argument(StrCat("Invalid ecLevel: '", s, "'"));

	auto findClosestECLevel = [](const std::vector<int>& list, int val) {
		int mIdx = -2, mAbs = 100;
		for (int i = 0; i < Size(list); ++i)
			if (int abs = std::abs(val - list[i]); abs < mAbs) {
				mIdx = i;
				mAbs = abs;
			}
		return mIdx + 1;
	};

	// Convert percentage to Zint
	if (s.back() == '%') {
		switch (symbology) {
		case BARCODE_QRCODE: return findClosestECLevel({20, 37, 55, 65}, res);
		case BARCODE_MICROQR: return findClosestECLevel({20, 37, 55}, res);
		case BARCODE_RMQR: return res <= 46 ? 2 : 4;
		case BARCODE_AZTEC: return findClosestECLevel({10, 23, 36, 50}, res);
		case BARCODE_GRIDMATRIX: return findClosestECLevel({10, 20, 30, 40, 50}, res);
		case BARCODE_HANXIN: return findClosestECLevel({8, 15, 23, 30}, res);
		case BARCODE_PDF417:
			// TODO: do something sensible with PDF417?
		default:
			return -1;
		}
	}

	switch (symbology) {
	case BARCODE_AZTEC:
	case BARCODE_QRCODE:
	case BARCODE_GRIDMATRIX:
		if (res >= 1 && res <= 5)
			return res;
		break;
	case BARCODE_HANXIN:
		if (res >= 1 && res <= 4)
			return res;
		break;
	case BARCODE_MICROQR:
		if (res >= 1 && res <= 3)
			return res;
		break;
	case BARCODE_PDF417:
		if (res >= 0 && res <= 8)
			return res;
		break;
	case BARCODE_RMQR:
		if (res == 2 || res == 4)
			return res;
		break;
	}

	return res;
};

static constexpr struct { BarcodeFormat format; SymbologyIdentifier si; } barcodeFormat2SymbologyIdentifier[] = {
	{BarcodeFormat::Aztec, {'z', '0', 3}}, // '1' GS1, '2' AIM
	{BarcodeFormat::Codabar, {'F', '0'}}, // if checksum processing were implemented and checksum present and stripped then modifier would be 4
	{BarcodeFormat::CodablockF, {'O', '4'}}, // '5' GS1
	{BarcodeFormat::Code128, {'C', '0'}}, // '1' GS1, '2' AIM
	{BarcodeFormat::Code16K, {'K', '0'}}, // '1' GS1, '2' AIM, '4' D1 PAD
	{BarcodeFormat::Code39, {'A', '0'}}, // '3' checksum, '4' extended, '7' checksum,extended
	{BarcodeFormat::Code39Ext, {'A', '4'}}, // '3' checksum, '4' extended, '7' checksum,extended
	{BarcodeFormat::Code93, {'G', '0'}}, // no modifiers
	{BarcodeFormat::DataBar, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataBarOmni, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataBarStk, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataBarStkOmni, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataBarExp, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataBarExpStk, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataBarLtd, {'e', '0', 0, AIFlag::GS1}},
	{BarcodeFormat::DataMatrix, {'d', '1', 3}}, // '2' GS1, '3' AIM
	{BarcodeFormat::DotCode, {'J', '0', 3}}, // '1' GS1, '2' AIM
	{BarcodeFormat::DXFilmEdge, {'X', 'F'}},
	{BarcodeFormat::EAN8, {'E', '4'}},
	{BarcodeFormat::EAN13, {'E', '0'}},
	{BarcodeFormat::GridMatrix, {'g', '0', 1}}, // '2' GS1, '4' AIM
	{BarcodeFormat::HanXin, {'h', '0', 1}}, // '2' GS1
	{BarcodeFormat::ITF, {'I', '0'}}, // '1' check digit
	{BarcodeFormat::MaxiCode, {'U', '0', 2}}, // '1' mode 2 or 3
	{BarcodeFormat::MicroPDF417, {'L', '2', -1}},
	{BarcodeFormat::MicroQRCode, {'Q', '1', 1}},
	{BarcodeFormat::PDF417, {'L', '2', -1}},
	{BarcodeFormat::QRCode, {'Q', '1', 1}}, // '3' GS1, '5' AIM
	{BarcodeFormat::RMQRCode, {'Q', '1', 1}}, // '3' GS1, '5' AIM
	{BarcodeFormat::TelepenAlpha, {'B', '0'}},
	{BarcodeFormat::TelepenNumeric, {'B', '1'}},
	{BarcodeFormat::TelepenNumAlpha, {'B', '2'}},
	{BarcodeFormat::TelepenAlphaNum, {'B', '4'}},
};

static SymbologyIdentifier SymbologyIdentifierZint2ZXing(const CreatorOptions& opts, const ByteArray& ba, const bool hasTelepenDLE, std::string_view &eanAddOn)
{
	using enum BarcodeFormat;

	const BarcodeFormat format = opts.format();

	auto i = FindIf(barcodeFormat2SymbologyIdentifier, [format](auto& v) { return v.format == format; });
	SymbologyIdentifier ret = i != std::end(barcodeFormat2SymbologyIdentifier) ? i->si : SymbologyIdentifier{SymbologyKey(format), '0'};

	if (format & (EAN8 | EAN13 | UPCA | UPCE)) {
		if (ba.size() > 13) { // Have EAN-2/5 add-on?
			ret.modifier = '3'; // Combined packet, EAN-13, UPC-A, UPC-E, with add-on
			eanAddOn = ba.asString(13);
		}
	} else if (opts.gs1() && format & AllGS1) {
		if (format & (Aztec | Code128 | Code16K | DotCode))
			ret.modifier = '1';
		else if (format == DataMatrix)
			ret.modifier = '2';
		else if (format & (QRCode | RMQRCode))
			ret.modifier = '3';
		ret.aiFlag = AIFlag::GS1;
	} else if (format == TelepenNumeric && hasTelepenDLE) {
		ret.modifier = '2';
	}

	return ret;
}

static std::string ECLevelZint2ZXing(const zint_symbol* zint)
{
	constexpr char EC_LABELS_QR[4] = {'L', 'M', 'Q', 'H'};

	const int symbology = zint->symbology;
	const int option_1 = zint->option_1;

	switch (symbology) {
	case BARCODE_AZTEC:
		if ((option_1 >> 8) >= 0 && (option_1 >> 8) <= 99)
			return std::to_string(option_1 >> 8) + "%";
		break;
	case BARCODE_MAXICODE:
		// Mode
		if (option_1 >= 2 && option_1 <= 6)
			return std::to_string(option_1);
		break;
	case BARCODE_PDF417:
	case BARCODE_PDF417COMP:
		// Convert to percentage
		if (option_1 >= 0 && option_1 <= 8) {
			int overhead = symbology == BARCODE_PDF417COMP ? 35 : 69;
			int cols = (zint->width - overhead) / 17;
			int tot_cws = zint->rows * cols;
			assert(tot_cws);
			return std::to_string((2 << option_1) * 100 / tot_cws) + "%";
		}
		break;
	case BARCODE_MICROPDF417:
		if ((option_1 >> 8) >= 0 && (option_1 >> 8) <= 99)
			return std::to_string(option_1 >> 8) + "%";
		break;
	case BARCODE_QRCODE:
	case BARCODE_MICROQR:
	case BARCODE_RMQR:
		// Convert to L/M/Q/H
		if (option_1 >= 1 && option_1 <= 4)
			return {EC_LABELS_QR[option_1 - 1]};
		break;
	case BARCODE_GRIDMATRIX:
		if (option_1 >= 1 && option_1 <= 5)
			return "L" + std::to_string(option_1);
		break;
	case BARCODE_HANXIN:
		if (option_1 >= 1 && option_1 <= 4)
			return "L" + std::to_string(option_1);
		break;
	default:
		break;
	}

	return {};
}

static QuadrilateralI PositionZint2ZXing(const CreatorOptions& opts, const BitMatrix& bits)
{
	const BarcodeFormat format = opts.format();
	int rotate = 0;
	if (auto val = opts.rotate(); val)
		rotate = *val;

	QuadrilateralI pos;
	int left, top, width, height;
	if (bits.findBoundingBox(left, top, width, height)) {

		// TODO: Hack
		if (format == BarcodeFormat::Aztec) {
			// Do nothing
		} else if (format & (BarcodeFormat::DataBarOmni | BarcodeFormat::DataBarStk)) {
			if (format == BarcodeFormat::DataBarStk) {
				width--;
				left++;
			} else {
				// Leave width & left
			}
			height--; // Point at bottommost
		} else if (format & (BarcodeFormat::DataBarExp | BarcodeFormat::DataBarExpStk)) {
			if (format == BarcodeFormat::DataBarExpStk) {
			} else {
				width--; // Point at rightmost
				height--; // Point at bottommost
				left++;
				width -= 2;
			}
		} else {
			width--; // Point at rightmost
			height--; // Point at bottommost
		}

		if (rotate == 90)
			pos = QuadrilateralI(PointI{left + width, top}, PointI{left + width, top + height}, PointI{left, top + height}, PointI{left, top});
		else if (rotate == 180)
			pos = QuadrilateralI(PointI{left + width, top + height}, PointI{left, top + height}, PointI{left, top}, PointI{left + width, top});
		else if (rotate == 270)
			pos = QuadrilateralI(PointI{left, top + height}, PointI{left, top}, PointI{left + width, top}, PointI{left + width, top + height});
		else
			pos = QuadrilateralI(PointI{left, top}, PointI{left + width, top}, PointI{left + width, top + height}, PointI{left, top + height});
	}
	return pos;
}

static int VersionZint2ZXing(const zint_symbol* zint)
{
	const int symbology = zint->symbology;
	const int option_2 = zint->option_2;

	switch (symbology) {
	case BARCODE_AZTEC:
		// Convert to layers (can differentiate between Compact and Full using `bits` dimensions)
		if (option_2 >= 1 && option_2 <= 36)
			return option_2 <= 4 ? option_2 : option_2 - 4;
		break;
	case BARCODE_DATAMATRIX:
		// Same as Zint
		if (option_2 >= 1 && option_2 <= 48)
			return option_2;
		break;
	case BARCODE_MICROQR:
		// Same as Zint
		if (option_2 >= 1 && option_2 <= 4)
			return option_2;
		break;
	case BARCODE_QRCODE:
		// Same as Zint
		if (option_2 >= 1 && option_2 <= 40)
			return option_2;
		break;
	case BARCODE_RMQR:
		// Same as Zint
		if (option_2 >= 1 && option_2 <= 32)
			return option_2;
		break;
	case BARCODE_GRIDMATRIX:
		// Same as Zint
		if (option_2 >= 1 && option_2 <= 13)
			return option_2;
		break;
	case BARCODE_HANXIN:
		// Same as Zint
		if (option_2 >= 1 && option_2 <= 84)
			return option_2;
		break;
	default:
		break;
	}
	return 0;
}

static int DataMaskZint2ZXing(const zint_symbol* zint)
{
	const int mask = (zint->option_3 >> 8) & 0x0F;

	switch (zint->symbology) {
	case BARCODE_MICROQR:
	case BARCODE_HANXIN:
		if (mask >= 1 && mask <= 4)
			return mask - 1;
		break;
	case BARCODE_DOTCODE:
	case BARCODE_QRCODE:
		if (mask >= 1 && mask <= 8)
			return mask - 1;
		break;
	case BARCODE_RMQR:
		return 4; // Set to 4 (pattern 100)
	default:
		break;
	}
	return -1;
}

#ifndef ZXING_READERS
// Convert bytes to UTF-8 code points 0-255
static std::string BinaryToUtf8(ByteView ba)
{
	std::string utf8;
	utf8.reserve(ba.size() * 2);
	for (auto c : ba)
		if (c < 0x80) {
			utf8.push_back(c);
		} else if (c < 0xC0) {
			utf8.push_back(0xC2);
			utf8.push_back(c);
		} else {
			utf8.push_back(0xC3);
			utf8.push_back(c - 0x40);
		}
	return utf8;
}
#endif

zint_symbol* CreatorOptions::zint() const
{
	using enum BarcodeFormat;

	auto& zint = d->zint;

	if (!zint) {
//		log_l("zint version: %d, sizeof(zint_symbol): %ld, options: %s", ZBarcode_Version(), sizeof(zint_symbol), options().c_str());
		zint.reset(ZBarcode_Create());

		switch (format()) {
#define X(NAME, SYM, VAR, FLAGS, ZINT, ENABLED, HRI) \
	case BarcodeFormat(ZX_BCF_ID(SYM, VAR)): zint->symbology = ZINT; break;
			ZX_BCF_LIST(X)
#undef X
		};

		if (zint->symbology == 0)
			throw std::invalid_argument(StrCat("Unsupported format: ", ToString(format())));

		if (format() == Code128 && gs1())
			zint->symbology = BARCODE_GS1_128;
		else if (format() == Code39 && tryCode39ExtendedMode())
			zint->symbology = BARCODE_EXCODE39;

		zint->scale = 0.5f;

		if (auto val = ecLevel(); val && !(format() & AllLinear))
			zint->option_1 = ParseECLevel(zint->symbology, *val);

		if (auto val = version(); val && !(format() & AllLinear))
			zint->option_2 = *val;

		if (auto val = columns(); val && format() & (DataBarExpStk | PDF417 | MicroPDF417 | CompactPDF417))
			zint->option_2 = *val;

		if (auto val = rows(); val && format() & (DataBarExpStk | PDF417))
			zint->option_3 = *val;

		if (auto val = dataMask(); val && format() & (QRCode | MicroQRCode))
			zint->option_3 = (zint->option_3 & 0xFF) | (*val + 1) << 8;

		if (format() == DataMatrix)
			zint->option_3 = (forceSquare() ? DM_SQUARE : DM_DMRE) | DM_ISO_144;

		zint->output_options |= addQuietZones() ? BARCODE_QUIET_ZONES : BARCODE_NO_QUIET_ZONES;
		if (auto val = height(); val && (format() & AllLinear))
			zint->height = *val;
		else
			zint->output_options |= COMPLIANT_HEIGHT;
		if (readerInit())
			zint->output_options |= READER_INIT;

		if (auto val = margin(); val) {
			zint->whitespace_width = zint->whitespace_height = *val;
		}
	}

	return zint.get();
}

#define CHECK(ZINT_CALL) \
	if (int err = (ZINT_CALL); err >= ZINT_ERROR) \
		throw std::invalid_argument(StrCat(zint->errtxt, " (retval: ", std::to_string(err), ")"));
#define CHECK_WARN(ZINT_CALL, WARN) \
	if (WARN = (ZINT_CALL); WARN >= ZINT_ERROR) \
		throw std::invalid_argument(StrCat(zint->errtxt, " (retval: ", std::to_string(WARN), ")"));

Barcode CreateBarcode(const void* data, int size, int mode, const CreatorOptions& opts)
{
	if (!data || size < 1)
		throw std::invalid_argument("Can not create a barcode from NULL or empty data");

	auto zint = opts.zint();
	const auto format = opts.format();
	auto src = reinterpret_cast<const unsigned char *>(data);

	zint->input_mode = mode == -1 || mode == UNICODE_MODE
						? opts.gs1() && (opts.format() & BarcodeFormat::AllGS1) ? GS1_MODE : UNICODE_MODE : mode;
	if ((zint->input_mode == UNICODE_MODE || zint->input_mode == GS1_MODE) && *src != '[')
		zint->input_mode |= GS1PARENS_MODE;
	if (opts.extraEscapeMode())
		zint->input_mode |= EXTRA_ESCAPE_MODE;
	zint->output_options |= OUT_BUFFER_INTERMEDIATE | BARCODE_NO_QUIET_ZONES | BARCODE_CONTENT_SEGS;
	if (opts.readerInit())
		zint->output_options |= READER_INIT;

	zint->show_hrt = 0;
	zint->output_options |= OUT_BUFFER_INTERMEDIATE | BARCODE_CONTENT_SEGS;

	ECI eci = ECI::Unknown;
	if (auto val = opts.eci(); val && ZBarcode_Cap(zint->symbology, ZINT_CAP_ECI)) {
		if (auto cs = CharacterSetFromString(*val); cs != CharacterSet::Unknown) {
			eci = ToECI(cs);
		} else if (std::all_of(val->begin(), val->end(), IsDigit<char>)) {
			eci = ToECI(std::stoi(*val));
		}
		if (eci != ECI::Unknown)
			zint->eci = ToInt(eci);
	}

	if (opts.debug())
		zint->debug = 1;

	int rotate = 0;
	if (auto val = opts.rotate(); val)
		rotate = *val;

	bool hasTelepenDLE = false;
	if (opts.format() == BarcodeFormat::Telepen && (std::all_of((const char*)data, (const char*)data + size, IsDigit<char>)))
		zint->symbology = BARCODE_TELEPEN_NUM;
	else if (opts.format() == BarcodeFormat::TelepenNumAlpha) {
		zint->symbology = BARCODE_TELEPEN_NUM;
		zint->option_2 = 1;
	} else if (opts.format() == BarcodeFormat::TelepenAlphaNum) {
		zint->symbology = BARCODE_TELEPEN;
		zint->option_2 = 1;
	}

	int warning;
	CHECK_WARN(ZBarcode_Encode_and_Buffer(zint, src, size, rotate), warning);

	if (eci == ECI::Unknown && warning == ZINT_WARN_USES_ECI)
		eci = ToECI(zint->content_segs[0].eci);

	assert(zint->content_seg_count == 1);
	const auto& content_seg = zint->content_segs[0];
	const int checksum_len = opts.format() == BarcodeFormat::Code93 && content_seg.length >= 2               ? 2
							 : Symbology(opts.format()) == BarcodeFormat::Telepen && content_seg.length >= 1 ? 1
																											 : 0;
	const size_t content_seg_len = static_cast<size_t>(content_seg.length - checksum_len);

	Content content;

	if (zint->eci || warning == ZINT_WARN_USES_ECI)
		content.switchEncoding(ECI(content_seg.eci));
	else
		content.switchEncoding(ToCharacterSet(ECI(content_seg.eci)));

	const bool checkForDLE = zint->symbology == BARCODE_TELEPEN_NUM || (zint->symbology == BARCODE_TELEPEN && zint->option_2 == 1);
	if ((zint->input_mode & 0x07) == UNICODE_MODE) {
		// `content_segs` returned as UTF-8
		std::string utf8(reinterpret_cast<const char *>(content_seg.source), content_seg_len);
		if (checkForDLE) {
			if (const auto dle = IndexOf(utf8, '\x10'); dle != -1) {
				utf8.erase(dle, 1);
				hasTelepenDLE = true;
			}
		}
		content.append(TextEncoder::FromUnicode(utf8, ToCharacterSet(ECI(content_seg.eci))));
#ifndef ZXING_READERS
		content.utf8Cache.push_back(std::move(utf8));
#endif
	} else {
		if (checkForDLE) {
			if (const unsigned char *dle = reinterpret_cast<const unsigned char *>(memchr(content_seg.source, '\x10', content_seg_len)); dle) {
				content.append({content_seg.source, static_cast<size_t>(dle - content_seg.source)});
				content.append({dle + 1, content_seg_len - static_cast<size_t>(dle + 1 - content_seg.source)});
				hasTelepenDLE = true;
			}
		} else {
			content.append({content_seg.source, content_seg_len});
		}
#ifndef ZXING_READERS
		content.utf8Cache.push_back(BinaryToUtf8(content.bytes));
#endif
	}

	std::string_view eanAddOn;
	content.symbology = SymbologyIdentifierZint2ZXing(opts, content.bytes, hasTelepenDLE, eanAddOn);

	DecoderResult decRes(std::move(content));
	decRes.setEcLevel(ECLevelZint2ZXing(zint));
	decRes.setVersionNumber(VersionZint2ZXing(zint));
	decRes.setReaderInit(zint->output_options & READER_INIT);

	std::string json;

	if (int dataMask = DataMaskZint2ZXing(zint); dataMask != -1)
		json += JsonProp(BarcodeExtra::DataMask, dataMask, -1 /*ignore*/);

	if ((format & (BarcodeFormat::MicroQRCode | BarcodeFormat::QRCode | BarcodeFormat::RMQRCode))) {
		json += JsonProp(BarcodeExtra::Version, format == BarcodeFormat::RMQRCode
										? "R" + ToString(QRCode::Version::SymbolSize(decRes.versionNumber(), QRCode::Type::rMQR), true)
										: (format == BarcodeFormat::MicroQRCode ? "M" : "") + std::to_string(decRes.versionNumber()));
	} else if (format == BarcodeFormat::DataMatrix) {
		json += JsonProp(BarcodeExtra::Version, std::to_string(zint->rows) + 'x' + std::to_string(zint->width));
	} else if (format & BarcodeFormat::EANUPC) {
		if (format == BarcodeFormat::UPCE) {
			std::string text(reinterpret_cast<const char *>(zint->text));
			if (auto pos = text.find('+'); pos != text.npos || (pos = text.find(' ')) != text.npos)
				text = text.substr(0, pos);
			json += JsonProp(BarcodeExtra::UPCE, text);
		}
		if (content.symbology.modifier == '3') // Have EAN-2/5 add-on?
			json += JsonProp(BarcodeExtra::EanAddOn, eanAddOn);
	}

	decRes.setJson(json);

	auto bits = BitMatrix(zint->bitmap_width, zint->bitmap_height);
	std::transform(zint->bitmap, zint->bitmap + zint->bitmap_width * zint->bitmap_height, bits.row(0).begin(),
				   [](unsigned char v) { return (v == '1') * BitMatrix::SET_V; });

	Position pos = PositionZint2ZXing(opts, bits);
	DetectorResult detRes(std::move(bits), std::move(pos));

	auto res = MatrixBarcode(std::move(decRes), std::move(detRes), opts.format());

	res.zint = std::move(opts.d->zint);

	// Reset zint for writing
	zint->show_hrt = 1;
	zint->output_options &= ~(OUT_BUFFER_INTERMEDIATE | BARCODE_CONTENT_SEGS);
	ZBarcode_Clear(zint);
	CHECK(ZBarcode_Encode(zint, src, size));

	return res;
}

Barcode CreateBarcodeFromText(std::string_view contents, const CreatorOptions& options)
{
	return CreateBarcode(contents.data(), contents.size(), -1 /*mode*/, options);
}

Barcode CreateBarcodeFromText(std::u8string_view contents, const CreatorOptions& options)
{
	return CreateBarcode(contents.data(), contents.size(), -1 /*mode*/, options);
}

Barcode CreateBarcodeFromBytes(const void* data, int size, const CreatorOptions& options)
{
	return CreateBarcode(data, size, DATA_MODE, options);
}

#else // ZXING_USE_ZINT

zint_symbol* CreatorOptions::zint() const { return nullptr; }

static Barcode CreateBarcode(BitMatrix&& bits, std::string_view contents, const CreatorOptions& opts)
{
	Content content;
	content.append(contents);

	DecoderResult decRes(std::move(content));
	DetectorResult detRes(std::move(bits), Rectangle<PointI>(0, 0, bits.width(), bits.height()));
	return MatrixBarcode(std::move(decRes), std::move(detRes), opts.format());
}

Barcode CreateBarcodeFromText(std::string_view contents, const CreatorOptions& opts)
{
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
	auto writer = MultiFormatWriter(opts.format()).setMargin(0);
#ifndef _MSC_VER
#pragma GCC diagnostic pop
#endif
	if (auto ecLevel = opts.ecLevel(); ecLevel && ecLevel->size() == 1 && strchr("012345678", (*ecLevel)[0]))
		writer.setEccLevel(std::stoi(*ecLevel));
	if (!IsAscii({(const uint8_t*)contents.data(), contents.size()}))
		writer.setEncoding(CharacterSet::UTF8); // write UTF8 (ECI value 26) for maximum compatibility

	return CreateBarcode(writer.encode(std::string(contents), 0, opts.format() & BarcodeFormat::AllLinear ? 50 : 0), contents, opts);
}

Barcode CreateBarcodeFromText(std::u8string_view contents, const CreatorOptions& opts)
{
	return CreateBarcodeFromText({reinterpret_cast<const char*>(contents.data()), contents.size()}, opts);
}

Barcode CreateBarcodeFromBytes(const void* data, int size, const CreatorOptions& opts)
{
	std::wstring bytes;
	for (uint8_t c : ByteView(data, size))
		bytes.push_back(c);

#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
	auto writer = MultiFormatWriter(opts.format()).setMargin(0);
#ifndef _MSC_VER
#pragma GCC diagnostic pop
#endif
	if (auto ecLevel = opts.ecLevel(); ecLevel && ecLevel->size() == 1 && strchr("012345678", (*ecLevel)[0]))
		writer.setEccLevel(std::stoi(*ecLevel));
	writer.setEncoding(CharacterSet::BINARY);

	return CreateBarcode(writer.encode(bytes, 0, opts.format() & BarcodeFormat::AllLinear ? 50 : 0), {(const char*)data, (size_t)size}, opts);
}

#endif // ZXING_USE_ZINT

#else // ZXING_WRITERS

zint_symbol* CreatorOptions::zint() const { return nullptr; }

Barcode CreateBarcodeFromText(std::string_view, const CreatorOptions&)
{
	throw std::runtime_error("This build of zxing-cpp does not support creating barcodes.");
}

Barcode CreateBarcodeFromText(std::u8string_view, const CreatorOptions&)
{
	throw std::runtime_error("This build of zxing-cpp does not support creating barcodes.");
}

Barcode CreateBarcodeFromBytes(const void*, int, const CreatorOptions&)
{
	throw std::runtime_error("This build of zxing-cpp does not support creating barcodes.");
}

#endif // ZXING_WRITERS

} // namespace ZXing
