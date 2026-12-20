/*
* Copyright 2016 Nu-book Inc.
* Copyright 2016 ZXing authors
*/
// SPDX-License-Identifier: Apache-2.0

#include "PDFDecoder.h"

#include "BitSource.h"
#include "CharacterSet.h"
#include "DecoderResult.h"
#include "Diagnostics.h"
#include "PDFCustomData.h"
#include "ZXAlgorithms.h"
#include "ZXBigInteger.h"
#include "ZXTestSupport.h"

#include <array>
#include <cassert>
#include <charconv>
#include <utility>

namespace ZXing::Pdf417 {

enum class Mode
{
	ALPHA,
	LOWER,
	MIXED,
	PUNCT,
	ALPHA_SHIFT,
	PUNCT_SHIFT
};

constexpr int TEXT_COMPACTION_MODE_LATCH = 900;
constexpr int BYTE_COMPACTION_MODE_LATCH = 901;
constexpr int NUMERIC_COMPACTION_MODE_LATCH = 902;
// 903-912 reserved in PDF417; assigned to MicroPDF417 function codewords
constexpr int MODE_SHIFT_TO_BYTE_COMPACTION_MODE = 913;
// 914-917 reserved in PDF417; assigned to MicroPDF417 function codewords
constexpr int MACRO_05 = 916;
constexpr int MACRO_06 = 917;
constexpr int LINKAGE_OTHER = 918;
// 919 reserved
constexpr int LINKAGE_EANUCC = 920; // GS1 Composite
constexpr int READER_INIT = 921; // Reader Initialisation/Programming
constexpr int MACRO_PDF417_TERMINATOR = 922;
constexpr int BEGIN_MACRO_PDF417_OPTIONAL_FIELD = 923;
constexpr int BYTE_COMPACTION_MODE_LATCH_6 = 924;
constexpr int ECI_USER_DEFINED = 925; // 810900-811799 (1 codeword)
constexpr int ECI_GENERAL_PURPOSE = 926; // 900-810899 (2 codewords)
constexpr int ECI_CHARSET = 927; // 0-899 (1 codeword)
constexpr int BEGIN_MACRO_PDF417_CONTROL_BLOCK = 928;

constexpr int MAX_NUMERIC_CODEWORDS = 15;

constexpr int MACRO_PDF417_OPTIONAL_FIELD_FILE_NAME = 0;
constexpr int MACRO_PDF417_OPTIONAL_FIELD_SEGMENT_COUNT = 1;
constexpr int MACRO_PDF417_OPTIONAL_FIELD_TIME_STAMP = 2;
constexpr int MACRO_PDF417_OPTIONAL_FIELD_SENDER = 3;
constexpr int MACRO_PDF417_OPTIONAL_FIELD_ADDRESSEE = 4;
constexpr int MACRO_PDF417_OPTIONAL_FIELD_FILE_SIZE = 5;
constexpr int MACRO_PDF417_OPTIONAL_FIELD_CHECKSUM = 6;

static const char* PUNCT_CHARS = ";<>@[\\]_`~!\r\t,:\n-.$/\"|*()?{}'";
static const char* MIXED_CHARS = "0123456789&\r\t,:#-.$/+%*=^";

constexpr int NUMBER_OF_SEQUENCE_CODEWORDS = 2;

inline bool IsECI(int code)
{
	return code >= ECI_USER_DEFINED && code <= ECI_CHARSET;
}

/**
* Whether a codeword terminates a Compaction mode.
*
* See ISO/IEC 15438:2015 5.4.2.5 (Text), 5.4.3.4 (Byte), 5.4.4.3 (Numeric)
*/
static bool TerminatesCompaction(int code)
{
	switch (code) {
	case TEXT_COMPACTION_MODE_LATCH:
	case BYTE_COMPACTION_MODE_LATCH:
	case NUMERIC_COMPACTION_MODE_LATCH:
	case BYTE_COMPACTION_MODE_LATCH_6:
	case BEGIN_MACRO_PDF417_CONTROL_BLOCK:
	case BEGIN_MACRO_PDF417_OPTIONAL_FIELD:
	case MACRO_PDF417_TERMINATOR: return true;
	}
	return false;
}

/**
* Helper to process ECIs.
**/
static int ProcessECI(const std::vector<int>& codewords, int codeIndex, const int length, const int code, Content& result)
{
	if (!IsECI(code))
		return codeIndex;

	int paramCount = code == ECI_GENERAL_PURPOSE ? 2 : 1;
	if (codeIndex < 0 || codeIndex + paramCount > length)
		throw FormatError();

	for (int i = 0; i < paramCount; ++i)
		if (codewords[codeIndex + i] >= TEXT_COMPACTION_MODE_LATCH)
			throw FormatError();

	if (code == ECI_CHARSET) {
		const int eci = codewords[codeIndex++];
		result.switchEncoding(ECI(eci));
		Diagnostics::fmt("ECI(%d,CS)", eci);
	} else {
		int paramCount = code == ECI_GENERAL_PURPOSE ? 2 : 1;
		if (codeIndex + paramCount > length)
			return codeIndex; // throw FormatError(); TODO: check why there are unit tests that expect this to be silently ignored
		if (code == ECI_GENERAL_PURPOSE) {
			int eci = (codewords[codeIndex] + 1) * 900 + (codeIndex + 1 < length ? codewords[codeIndex + 1] : 0);
			Diagnostics::fmt("ECI(%d,GP)", eci);
		} else {
			int eci = codewords[codeIndex] + 810900;
			Diagnostics::fmt("ECI(%d,GP)", eci);
		}
		codeIndex += paramCount; // Don't currently handle non-character set ECIs so just ignore
	}

	return codeIndex;
}

/**
* The Text Compaction mode includes all the printable ASCII characters
* (i.e. values from 32 to 126) and three ASCII control characters: HT or tab
* (ASCII value 9), LF or line feed (ASCII value 10), and CR or carriage
* return (ASCII value 13). The Text Compaction mode also includes various latch
* and shift characters which are used exclusively within the mode. The Text
* Compaction mode encodes up to 2 characters per codeword. The compaction rules
* for converting data into PDF417 codewords are defined in 5.4.2.2. The sub-mode
* switches are defined in 5.4.2.3.
*
* @param textCompactionData The text compaction data.
* @param length             The size of the text compaction data.
* @param result             The data in the character set encoding.
*/
static void DecodeTextCompaction(const std::vector<int>& textCompactionData, int length, Content& result, Mode initialMode = Mode::ALPHA)
{
	// Beginning from an initial state of the Alpha sub-mode
	// The default compaction mode for PDF417 in effect at the start of each symbol shall always be Text
	// Compaction mode Alpha sub-mode (uppercase alphabetic). A latch codeword from another mode to the Text
	// Compaction mode shall always switch to the Text Compaction Alpha sub-mode.
	Mode subMode = initialMode;
	Mode priorToShiftMode = Mode::ALPHA;
	int i = 0;
	while (i < length) {
		int subModeCh = textCompactionData[i];

		// Note only have ECI and MODE_SHIFT_TO_BYTE_COMPACTION_MODE function codewords in text compaction array
		if (IsECI(subModeCh)) {
			i = ProcessECI(textCompactionData, i + 1, length, subModeCh, result);
			continue;
		}
		if (subModeCh == MODE_SHIFT_TO_BYTE_COMPACTION_MODE) {
			i++;
			while (i < length && IsECI(textCompactionData[i]))
				i = ProcessECI(textCompactionData, i + 1, length, textCompactionData[i], result);

			if (i < length)
				result.push_back((uint8_t)textCompactionData[i++]);

			continue;
		}

		char ch = 0;
		switch (subMode) {
		case Mode::ALPHA:
		case Mode::LOWER:
			// Alpha (uppercase alphabetic) or Lower (lowercase alphabetic)
			if (subModeCh < 26) {
				// Upper/lowercase character
				ch = (char)((subMode == Mode::ALPHA ? 'A' : 'a') + subModeCh);
			} else if (subModeCh == 26) { // Space
				ch = ' ';
			} else if (subModeCh == 27 && subMode == Mode::ALPHA) { // LL
				subMode = Mode::LOWER;
				Diagnostics::put("LL");
			} else if (subModeCh == 27 && subMode == Mode::LOWER) { // AS
				// Shift to alpha
				priorToShiftMode = subMode;
				subMode = Mode::ALPHA_SHIFT;
				Diagnostics::put("AS");
			} else if (subModeCh == 28) { // ML
				subMode = Mode::MIXED;
				Diagnostics::put("ML");
			}
			// 29 PS - ignore if last or followed by Shift to Byte, 5.4.2.4 (b) (1)
			else if (i + 1 < length && textCompactionData[i + 1] != MODE_SHIFT_TO_BYTE_COMPACTION_MODE) {
				// Shift to punctuation
				priorToShiftMode = subMode;
				subMode = Mode::PUNCT_SHIFT;
				Diagnostics::put("PS");
			}
			break;

		case Mode::MIXED:
			// Mixed (numeric and some punctuation)
			if (subModeCh < 25) {
				ch = MIXED_CHARS[subModeCh];
			} else if (subModeCh == 25) { // PL
				subMode = Mode::PUNCT;
				Diagnostics::put("PL");
			} else if (subModeCh == 26) { // Space
				ch = ' ';
			} else if (subModeCh == 27) { // LL
				subMode = Mode::LOWER;
				Diagnostics::put("LL");
			} else if (subModeCh == 28) { // AL
				subMode = Mode::ALPHA;
				Diagnostics::put("AL");
			}
			// 29 PS - ignore if last or followed by Shift to Byte, 5.4.2.4 (b) (1)
			else if (i + 1 < length && textCompactionData[i + 1] != MODE_SHIFT_TO_BYTE_COMPACTION_MODE) {
				// Shift to punctuation
				priorToShiftMode = subMode;
				subMode = Mode::PUNCT_SHIFT;
				Diagnostics::put("PS");
			}
			break;

		case Mode::PUNCT:
			// Punctuation
			if (subModeCh < 29)
				ch = PUNCT_CHARS[subModeCh];
			else { // 29 AL - note not ignored if followed by Shift to Byte, 5.4.2.4 (b) (2)
				subMode = Mode::ALPHA;
				Diagnostics::put("AL");
			}
			break;

		case Mode::ALPHA_SHIFT:
			// Restore sub-mode
			subMode = priorToShiftMode;
			if (subModeCh < 26)
				ch = (char)('A' + subModeCh);
			else if (subModeCh == 26) // Space
				ch = ' ';
			else // 27 LL, 28 ML, 29 PS used as padding
				Diagnostics::put("PAD");
			break;

		case Mode::PUNCT_SHIFT:
			// Restore sub-mode
			subMode = priorToShiftMode;
			if (subModeCh < 29)
				ch = PUNCT_CHARS[subModeCh];
			else { // 29 AL
				subMode = Mode::ALPHA;
				Diagnostics::put("AL");
			}
			break;
		}
		if (ch != 0)
			result.push_back(ch); // Append decoded character to result
		i++;
	}
}

/*
* Helper to put ECI codewords into Text Compaction array.
*/
static int ProcessTextECI(std::vector<int>& textCompactionData, int& index, const std::vector<int>& codewords, int codeIndex,
						  const int code)
{
	int paramCount = code == ECI_GENERAL_PURPOSE ? 2 : 1;

	textCompactionData[index++] = code;
	for (int i = codeIndex; i < codeIndex + paramCount; ++i) {
		if (i >= codewords[0] || codewords[i] >= TEXT_COMPACTION_MODE_LATCH)
			throw FormatError();
		textCompactionData[index++] = codewords[i];
	}

	return codeIndex + paramCount;
}

/**
* Text Compaction mode (see 5.4.1.5) permits all printable ASCII characters to be
* encoded, i.e. values 32 - 126 inclusive in accordance with ISO/IEC 646 (IRV), as
* well as selected control characters.
*
* @param codewords     The array of codewords (data + error)
* @param codeIndex     The current index into the codeword array.
* @param result        The data in the character set encoding.
* @return The next index into the codeword array.
*/
static int TextCompaction(const std::vector<int>& codewords, int codeIndex, Content& result, Mode initialMode = Mode::ALPHA)
{
	// 2 characters per codeword
	std::vector<int> textCompactionData((codewords[0] - codeIndex) * 2, 0);

	int index = 0;
	bool end = false;

	while ((codeIndex < codewords[0]) && !end) {
		int code = codewords[codeIndex++];
		if (code < TEXT_COMPACTION_MODE_LATCH) {
			textCompactionData[index] = code / 30;
			textCompactionData[index + 1] = code % 30;
			index += 2;
		} else {
			switch (code) {
			case MODE_SHIFT_TO_BYTE_COMPACTION_MODE:
				// The Mode Shift codeword 913 shall cause a temporary
				// switch from Text Compaction mode to Byte Compaction mode.
				// This switch shall be in effect for only the next codeword,
				// after which the mode shall revert to the prevailing sub-mode
				// of the Text Compaction mode. Codeword 913 is only available
				// in Text Compaction mode; its use is described in 5.4.2.4.
				textCompactionData[index++] = MODE_SHIFT_TO_BYTE_COMPACTION_MODE;
				// 5.5.3.1 allows ECIs anywhere in Text Compaction, including after a Shift to Byte
				while (codeIndex < codewords[0] && IsECI(codewords[codeIndex])) {
					codeIndex = ProcessTextECI(textCompactionData, index, codewords, codeIndex + 1, codewords[codeIndex]);
				}
				if (codeIndex >= codewords[0] || codewords[codeIndex] > 255)
					throw FormatError();
				textCompactionData[index++] = codewords[codeIndex++]; // Byte to shift
				break;
			case ECI_CHARSET:
			case ECI_GENERAL_PURPOSE:
			case ECI_USER_DEFINED:
				codeIndex = ProcessTextECI(textCompactionData, index, codewords, codeIndex, code);
				break;
			case 903: // Insert group separator (GS) in Macro_06 (MicroPDF417)
			case 904:
			case 905:
				if (initialMode == Mode::MIXED) {
					textCompactionData[index++] = MODE_SHIFT_TO_BYTE_COMPACTION_MODE;
					textCompactionData[index++] = 29; // GS
					break;
				}
				[[fallthrough]];
			default:
				if (!TerminatesCompaction(code)) {
					Diagnostics::fmt("TERMError(%d)", code);
					throw FormatError("Reserved codeword encountered in Text Compaction mode");
				}

				codeIndex--;
				end = true;
				break;
			}
		}
	}
	DecodeTextCompaction(textCompactionData, index, result, initialMode);
	return codeIndex;
}

/*
* Helper for Byte Compaction to look ahead and count 5-codeword batches and trailing bytes, with some checking of
* format errors.
*/
static int CountByteBatches(int mode, const std::vector<int>& codewords, int codeIndex, int& trailingCount)
{
	int count = 0;
	trailingCount = 0;

	while (codeIndex < codewords[0]) {
		int code = codewords[codeIndex++];
		if (code >= TEXT_COMPACTION_MODE_LATCH) {
			if (mode == BYTE_COMPACTION_MODE_LATCH_6 && count && count % 5) {
				Diagnostics::put("BYTE6Error");
				throw FormatError();
			}
			if (IsECI(code)) {
				if (codeIndex >= codewords[0]) {
					Diagnostics::put("ECIError");
					throw FormatError();
				}
				codeIndex += code == ECI_GENERAL_PURPOSE ? 2 : 1;
				continue;
			}
			if (!TerminatesCompaction(code)) {
				Diagnostics::fmt("LINKAGEError(%d)", code);
				throw FormatError();
			}
			break;
		}
		count++;
	}
	if (codeIndex > codewords[0]) {
		Diagnostics::put("CODEIDXError");
		throw FormatError();
	}

	if (count == 0)
		return 0;

	if (mode == BYTE_COMPACTION_MODE_LATCH) {
		trailingCount = count % 5;
		if (trailingCount == 0) {
			trailingCount = 5;
			count -= 5;
		}
	} else { // BYTE_COMPACTION_MODE_LATCH_6
		if (count % 5 != 0) {
			Diagnostics::put("BYTECOMPError");
			throw FormatError();
		}
	}

	return count / 5;
}

/*
* Helper to handle Byte Compaction ECIs.
*/
static int ProcessByteECIs(const std::vector<int>& codewords, int codeIndex, Content& result)
{
	while (codeIndex < codewords[0] && codewords[codeIndex] >= TEXT_COMPACTION_MODE_LATCH
			&& !TerminatesCompaction(codewords[codeIndex])) {
		int code = codewords[codeIndex++];
		if (!IsECI(code))
			throw FormatError();
		codeIndex = ProcessECI(codewords, codeIndex, codewords[0], code, result);
	}

	return codeIndex;
}

/**
* Byte Compaction mode (see 5.4.3) permits all 256 possible 8-bit byte values to be encoded.
* This includes all ASCII characters value 0 to 127 inclusive and provides for international
* character set support.
*
* @param mode          The byte compaction mode i.e. 901 or 924
* @param codewords     The array of codewords (data + error)
* @param codeIndex     The current index into the codeword array.
* @param result        The data in the character set encoding.
* @return The next index into the codeword array.
*/
static int ByteCompaction(int mode, const std::vector<int>& codewords, int codeIndex, Content& result)
{
	// Count number of 5-codeword batches and trailing bytes
	int trailingCount;
	int batches = CountByteBatches(mode, codewords, codeIndex, trailingCount);

	// Deal with initial ECIs
	codeIndex = ProcessByteECIs(codewords, codeIndex, result);

	for (int batch = 0; batch < batches; batch++) {
		int64_t value = 0;
		for (int count = 0; count < 5; count++) {
			// Per ISO/IEC 15438:2015 5.5.3.2, ECI shall not appear within a 5-codeword data group
			if (codeIndex >= codewords[0] || codewords[codeIndex] >= TEXT_COMPACTION_MODE_LATCH)
				throw FormatError();
			value = 900 * value + codewords[codeIndex++];
		}

		for (int j = 0; j < 6; ++j)
			result.push_back((uint8_t)(value >> (8 * (5 - j))));

		// Deal with inter-batch ECIs
		codeIndex = ProcessByteECIs(codewords, codeIndex, result);
	}

	for (int i = 0; i < trailingCount && codeIndex < codewords[0]; i++) {
		if (codewords[codeIndex] > 255)
			throw FormatError();
		result.push_back((uint8_t)codewords[codeIndex++]);
		// Deal with inter-byte ECIs
		codeIndex = ProcessByteECIs(codewords, codeIndex, result);
	}

	return codeIndex;
}


/**
* Convert a list of Numeric Compacted codewords from Base 900 to Base 10.
*
* @param codewords The array of codewords
* @param count     The number of codewords
* @return The decoded string representing the Numeric data.
*/
/*
EXAMPLE
Encode the fifteen digit numeric string 000213298174000
Prefix the numeric string with a 1 and set the initial value of
t = 1 000 213 298 174 000
Calculate codeword 0
d0 = 1 000 213 298 174 000 mod 900 = 200

t = 1 000 213 298 174 000 div 900 = 1 111 348 109 082
Calculate codeword 1
d1 = 1 111 348 109 082 mod 900 = 282

t = 1 111 348 109 082 div 900 = 1 234 831 232
Calculate codeword 2
d2 = 1 234 831 232 mod 900 = 632

t = 1 234 831 232 div 900 = 1 372 034
Calculate codeword 3
d3 = 1 372 034 mod 900 = 434

t = 1 372 034 div 900 = 1 524
Calculate codeword 4
d4 = 1 524 mod 900 = 624

t = 1 524 div 900 = 1
Calculate codeword 5
d5 = 1 mod 900 = 1
t = 1 div 900 = 0
Codeword sequence is: 1, 624, 434, 632, 282, 200

Decode the above codewords involves
1 x 900 power of 5 + 624 x 900 power of 4 + 434 x 900 power of 3 +
632 x 900 power of 2 + 282 x 900 power of 1 + 200 x 900 power of 0 = 1000213298174000

Remove leading 1 =>  Result is 000213298174000
*/
static std::string DecodeBase900toBase10(const std::vector<int>& codewords, int endIndex, int count)
{
	if (count < 1 || count > 16 || endIndex < count || endIndex > Size(codewords))
		throw FormatError();

	for (int i = endIndex - count; i < endIndex; ++i)
		if (codewords[i] >= 900)
			throw FormatError();

	// Table containing values for the exponent of 900.
	static const auto EXP900 = []() {
		std::array<BigInteger, 16> table = {1, 900};
		for (size_t i = 2; i < table.size(); ++i)
			table[i] = table[i - 1] * 900;
		return table;
	}();

	Diagnostics::fmt("B900B10(%d)", count);
	assert(count <= 16);

	BigInteger result;
	for (int i = 0; i < count; i++)
		result += EXP900[count - i - 1] * codewords[endIndex - count + i];

	std::string resultString = result.toString();
	if (!resultString.empty() && resultString.front() == '1')
		return resultString.substr(1);

	Diagnostics::fmt("BASE900Error(%s)", resultString.c_str());
	throw FormatError();
}


/**
* Numeric Compaction mode (see 5.4.4) permits efficient encoding of numeric data strings.
*
* @param codewords The array of codewords (data + error)
* @param codeIndex The current index into the codeword array.
* @param result    The decoded data is appended to the result.
* @return The next index into the codeword array.
*/
static int NumericCompaction(const std::vector<int>& codewords, int codeIndex, Content& result)
{
	int count = 0;

	while (codeIndex < codewords[0]) {
		int code = codewords[codeIndex];
		if (code < TEXT_COMPACTION_MODE_LATCH) {
			count++;
			codeIndex++;
		}
		if (count > 0 && (count == MAX_NUMERIC_CODEWORDS || codeIndex == codewords[0] || code >= TEXT_COMPACTION_MODE_LATCH)) {
			result.append(DecodeBase900toBase10(codewords, codeIndex, count));
			count = 0;
		}

		if (code >= TEXT_COMPACTION_MODE_LATCH) {
			if (IsECI(code)) {
				// As operating in Basic Channel Mode (i.e. not embedding backslashed ECIs and doubling backslashes)
				// allow ECIs anywhere in Numeric Compaction (i.e. ISO/IEC 15438:2015 5.5.3.4 doesn't apply).
				codeIndex = ProcessECI(codewords, codeIndex + 1, codewords[0], code, result);
			} else if (TerminatesCompaction(code)) {
				break;
			} else {
				Diagnostics::fmt("NUMError(%d)", code);
				throw FormatError();
			}
		}
	}
	return codeIndex;
}

/*
* Helper to deal with optional text fields in Macros.
*/
static int DecodeMacroOptionalTextField(const std::vector<int>& codewords, int codeIndex, std::string& field)
{
	Content result;
	// Each optional field begins with an implied reset to ECI 2 (Annex H.2.3). ECI 2 is ASCII for 0-127, and Cp437
	// for non-ASCII (128-255). Text optional fields can contain ECIs.
	result.defaultCharset = CharacterSet::Cp437;

	codeIndex = TextCompaction(codewords, codeIndex, result);

	// Converting to UTF-8 (backward-incompatible change for non-ASCII chars)
	field = result.utf8();

	return codeIndex;
}

/*
* Helper to deal with optional numeric fields in Macros.
*/
template<typename T>
int DecodeMacroOptionalNumericField(const std::vector<int>& codewords, int codeIndex, T& field)
{
	Content result;
	// Each optional field begins with an implied reset to ECI 2 (Annex H.2.3). ECI 2 is ASCII for 0-127, and Cp437
	// for non-ASCII (128-255). Text optional fields can contain ECIs.
	result.defaultCharset = CharacterSet::Cp437;

	codeIndex = NumericCompaction(codewords, codeIndex, result);

	auto txt = result.utf8();
	if (std::from_chars(txt.data(), txt.data()+txt.size(), field).ec != std::errc())
		throw FormatError();

	return codeIndex;
}

ZXING_EXPORT_TEST_ONLY
int DecodeMacroBlock(const std::vector<int>& codewords, int codeIndex, PDF417CustomData& customData)
{
	if (codewords.empty()) {
		Diagnostics::put("MACROBLKEmpty");
		throw FormatError();
	}

	int maxLength = codewords[0];
	if (maxLength < 1 || maxLength > Size(codewords) || codeIndex < 0
		|| codeIndex + NUMBER_OF_SEQUENCE_CODEWORDS > maxLength) {
		Diagnostics::put("MACROBLKError");
		throw FormatError();
	}

	std::string strBuf = DecodeBase900toBase10(codewords, codeIndex += NUMBER_OF_SEQUENCE_CODEWORDS, NUMBER_OF_SEQUENCE_CODEWORDS);

	if (std::from_chars(strBuf.data(), strBuf.data() + strBuf.size(), customData.segmentIndex).ec != std::errc())
		throw FormatError();
	Diagnostics::fmt("SegIdx(%s)", strBuf.c_str());

	// Decoding the fileId codewords as 0-899 numbers, each 0-filled to width 3. This follows the spec
	// (See ISO/IEC 15438:2015 Annex H.6) and preserves all info, but some generators (e.g. TEC-IT) write
	// the fileId using text compaction, so in those cases the fileId will appear mangled.
	std::string fileId;
	for (; codeIndex < codewords[0] && codewords[codeIndex] < TEXT_COMPACTION_MODE_LATCH; codeIndex++) {
		fileId += ToString(codewords[codeIndex], 3);
	}
	customData.fileId = fileId;
	Diagnostics::fmt("FileId(%s)", fileId.c_str());

	int optionalFieldsStart = -1;
	if (codeIndex < codewords[0] && codewords[codeIndex] == BEGIN_MACRO_PDF417_OPTIONAL_FIELD)
		optionalFieldsStart = codeIndex + 1;

	while (codeIndex < codewords[0]) {
		switch (codewords[codeIndex]) {
		case BEGIN_MACRO_PDF417_OPTIONAL_FIELD: {
			codeIndex++;
			if (codeIndex >= codewords[0])
				break;
			switch (codewords[codeIndex]) {
			case MACRO_PDF417_OPTIONAL_FIELD_FILE_NAME: {
				codeIndex = DecodeMacroOptionalTextField(codewords, codeIndex + 1, customData.fileName);
				Diagnostics::fmt("FileName(%s)", customData.fileName.c_str());
				break;
			}
			case MACRO_PDF417_OPTIONAL_FIELD_SENDER: {
				codeIndex = DecodeMacroOptionalTextField(codewords, codeIndex + 1, customData.sender);
				Diagnostics::fmt("Sender(%s)", customData.sender.c_str());
				break;
			}
			case MACRO_PDF417_OPTIONAL_FIELD_ADDRESSEE: {
				codeIndex = DecodeMacroOptionalTextField(codewords, codeIndex + 1, customData.addressee);
				Diagnostics::fmt("Addressee(%s)", customData.addressee.c_str());
				break;
			}
			case MACRO_PDF417_OPTIONAL_FIELD_SEGMENT_COUNT: {
				codeIndex = DecodeMacroOptionalNumericField(codewords, codeIndex + 1, customData.segmentCount);
				Diagnostics::fmt("SegmentCount(%d)", narrow_cast<int>(customData.segmentCount));
				break;
			}
			case MACRO_PDF417_OPTIONAL_FIELD_TIME_STAMP: {
				codeIndex = DecodeMacroOptionalNumericField(codewords, codeIndex + 1, customData.timestamp);
				Diagnostics::put("Timestamp");
				break;
			}
			case MACRO_PDF417_OPTIONAL_FIELD_CHECKSUM: {
				codeIndex = DecodeMacroOptionalNumericField(codewords, codeIndex + 1, customData.checksum);
				Diagnostics::fmt("Checksum(%d)", static_cast<int>(customData.checksum));
				break;
			}
			case MACRO_PDF417_OPTIONAL_FIELD_FILE_SIZE: {
				codeIndex = DecodeMacroOptionalNumericField(codewords, codeIndex + 1, customData.fileSize);
				Diagnostics::put("FileSize");
				break;
			}
			default: Diagnostics::put("MACROOPTError"); throw FormatError(); break;
			}
			break;
		}
		case MACRO_PDF417_TERMINATOR:
			codeIndex++;
			customData.isLastSegment = true;
			Diagnostics::put("MACROTerm");
			[[fallthrough]];
		case TEXT_COMPACTION_MODE_LATCH:
			while (codeIndex < codewords[0]) {
				if (codewords[codeIndex++] != TEXT_COMPACTION_MODE_LATCH)
					throw FormatError();
			}
			break;
		default: Diagnostics::put("MACROError"); throw FormatError(); break;
		}
	}

	// copy optional fields to additional options
	if (optionalFieldsStart != -1) {
		int optionalFieldsLength = codeIndex - optionalFieldsStart;
		if (customData.isLastSegment)
			optionalFieldsLength--; // do not include terminator

		customData.optionalData =
			std::vector<int>(codewords.begin() + optionalFieldsStart, codewords.begin() + optionalFieldsStart + optionalFieldsLength);
	}

	return codeIndex;
}

const int GF_NUMERIC = 110;
const int GF_ALPHANUMERIC = 97;
const int GF_ISOIEC = 105;

void DecodeCompositeEncodingMode10(BitSource &bits, ByteArray &ret)
{
	if (bits.available() < 2) {
		Diagnostics::put("CompMode10Error");
		throw FormatError();
	}

	int b = bits.readBits(2);
	if (b == 3) {
		// No date data, emit lot no. AI
		ret.append("10");
	} else {
		if (bits.available() < 17) {
			Diagnostics::put("CompMode10Error2");
			throw FormatError();
		}
		int d = bits.readBits(16);
		int yy = d / 384;
		int mm = (d - yy * 384) / 32 + 1;
		int dd = d % 32;

		if (bits.readBits(1) == 0) {
			ret.append("11"); // Production date
		} else {
			ret.append("17"); // Expiration date
		}
		ret.push_back('0' + (yy / 10));
		ret.push_back('0' + (yy % 10));
		ret.push_back('0' + (mm / 10));
		ret.push_back('0' + (mm % 10));
		ret.push_back('0' + (dd / 10));
		ret.push_back('0' + (dd % 10));

		if (bits.available() >= 7) {
			if (bits.available() >= 9 && bits.peekBits(9) == 15) { // Alphanumeric latch & FNC1/Numeric latch
				// No lot no.
				(void)bits.readBits(9); // Discard FNC1
			} else {
				int b7 = (bits.peekBits(7) - 8);
				int d1 = b7 / 11;
				int d2 = b7 - d1 * 11;
				if (d1 == 10 && d2 == 10) { // 2 FNC1s not allowed
					Diagnostics::put("CompNumError2");
					throw FormatError();
				} else {
					if (d1 == 10) { // FNC1
						// No lot no., discard FNC1
						ret.push_back('0' + d2);
					} else {
						ret.append("10"); // Lot no.
						ret.push_back('0' + d1);
						ret.push_back(d2 == 10 ? '\x1D' : '0' + d2);
					}
					(void)bits.readBits(7); // Consume
				}
			}
		} else {
			ret.append("10"); // Lot no.
		}
	}
}

ByteArray DecodeComposite(const Content& result)
{
	ByteArray ret;
	BitSource bits(result.bytes);

	int mode = GF_NUMERIC;

	if (bits.available() < 2) {
		Diagnostics::put("DecodeCompError");
		throw FormatError();
	}

	const int b1 = bits.readBits(1);
	if (b1 != 0) {
		int b2 = bits.readBits(1);
		if (b2 == 0) {
			DecodeCompositeEncodingMode10(bits, ret);
		} else {
			//DecodeCompositeEncodingMode11(bits, ret, mode);
		}
	}

	bool tail = false;
	while (bits.available() && !tail) {
		switch (mode) {
		case GF_NUMERIC: {
				if (bits.available() < 4) {
					tail = true;
					break;
				}
				int b4 = bits.readBits(4);
				if (b4 == 0) {
					mode = GF_ALPHANUMERIC;
					break;
				}
				if (bits.available() < 3) {
					Diagnostics::put("CompNumError1");
					throw FormatError();
					break;
				}
				int b7 = ((b4 << 3) | bits.readBits(3)) - 8;
				int d1 = b7 / 11;
				int d2 = b7 - d1 * 11;
				if (d1 == 10 && d2 == 10) { // 2 FNC1s not allowed
					Diagnostics::put("CompNumError2");
					throw FormatError();
					break;
				}
				ret.push_back(d1 == 10 ? '\x1D' : '0' + d1);
				ret.push_back(d2 == 10 ? '\x1D' : '0' + d2);
			}
			break;
		case GF_ALPHANUMERIC: {
				if (bits.available() < 3) {
					tail = true;
					break;
				}
				int b3 = bits.readBits(3);
				if (b3 == 0) {
					mode = GF_NUMERIC;
					break;
				}
				if (b3 & 0x4) {
					if (bits.available() < 3) {
						Diagnostics::put("CompAlphNumError1");
						throw FormatError();
						break;
					}
					int val = ((b3 & 0x3) << 3) | bits.readBits(3);
					if (val < 26) {
						ret.push_back('A' + val);
					} else if (val < 31) {
						static const char gf_alphanum_puncs[] = "*,-./";
						ret.push_back(gf_alphanum_puncs[val - 26]);
					} else {
						assert(val == 31);
						/* Ignore Symbol Separator */
						mode = GF_NUMERIC;
						break;
					}
				} else {
					if (bits.available() < 2) {
						Diagnostics::put("CompAlphNumError2");
						throw FormatError();
						break;
					}
					int val = (b3 << 2) | bits.readBits(2);
					if (val == 15) {
						ret.push_back('\x1D');
						mode = GF_NUMERIC;
						break;
					}
					if (val == 4) {
						mode = GF_ISOIEC;
						break;
					}
					if (val < 4) {
						/* Error */
						Diagnostics::put("CompAlphNumError3");
						throw FormatError();
						break;
					}
					ret.push_back('0' + val - 5);
				}
			}
			break;
		case GF_ISOIEC:
			if (bits.available() < 3) {
				tail = true;
				break;
			}
			int b3 = bits.readBits(3);
			if (b3 == 0) {
				mode = GF_NUMERIC;
				break;
			}
			if (b3 & 4) {
				if (bits.available() < 4) {
					Diagnostics::put("CompISOError1");
					throw FormatError();
					break;
				}
				int b7 = ((b3 & 0x3) << 4) | bits.readBits(4);
				if (b7 < 52) {
					if (b7 < 26) {
						ret.push_back('A' + b7);
					} else {
						ret.push_back('a' + b7);
					}
				} else {
					if (bits.available() < 1) {
						Diagnostics::put("CompISOError2");
						throw FormatError();
						break;
					}
					int val = (b7 << 1) | bits.readBits(1);
					if (val > 104 && val < 125) {
						static const char gf_isoiec_puncs[] = "!\"%&'()*+,-./:;<=>?_ "; /* Note contains space, not in cset82 */
						ret.push_back(gf_isoiec_puncs[val - 104]);
					} else if (val == 125) {
						/* Ignore Symbol Separator */
						mode = GF_NUMERIC;
						break;
					} else {
						/* Error */
						Diagnostics::put("CompISOError3");
						throw FormatError();
						break;
					}
				}
			} else {
				if (bits.available() < 2) {
					break;
				}
				int val = (b3 << 2) | bits.readBits(2);
				if (val == 15) {
					ret.push_back('\x1D');
					mode = GF_NUMERIC;
					break;
				}
				if (val == 4) {
					mode = GF_ALPHANUMERIC;
					break;
				}
				if (val < 4) {
					/* Error */
					Diagnostics::put("CompISOError5");
					throw FormatError();
					break;
				}
				ret.push_back('0' + val - 5);
			}
			break;
		}
	}
	if (tail) {
		int num = bits.available();
		int val = bits.readBits(num);
		Diagnostics::fmt("DecodeCompTail: %d (%d bits)", val, num);
	}

	return ret;
}

DecoderResult Decode(const std::vector<int>& codewords, bool microPDF417)
{
	Diagnostics::fmt("  Codewords:  (%d)", Size(codewords)); Diagnostics::dump(codewords, "\n");

	if (codewords.empty() || codewords[0] < 1 || codewords[0] > Size(codewords))
		return FormatError();

	if (std::any_of(codewords.begin() + 1, codewords.begin() + codewords[0], [](int c) { return c < 0 || c > 928; }))
		return FormatError();

	Content result;
	result.symbology = {'L', '2', -1};
	result.defaultCharset = CharacterSet::ISO8859_1;

	bool readerInit = false;
	bool macro = false;
	bool composite = false;
	auto customData = std::make_shared<PDF417CustomData>();

	Diagnostics::put("  Decode:     ");

	try {
		for (int codeIndex = 1; codeIndex < codewords[0];) {
			int code = codewords[codeIndex++];
			switch (code) {
			case TEXT_COMPACTION_MODE_LATCH:
				Diagnostics::put("TEXT");
				codeIndex = TextCompaction(codewords, codeIndex, result);
				break;
			case MODE_SHIFT_TO_BYTE_COMPACTION_MODE:
				Diagnostics::put("TEXT");
				// This should only be encountered once in this loop, when default Text Compaction mode applies
				// (see default case below)
				codeIndex = TextCompaction(codewords, codeIndex - 1, result);
				break;
			case BYTE_COMPACTION_MODE_LATCH:
			case BYTE_COMPACTION_MODE_LATCH_6:
				Diagnostics::put(code == BYTE_COMPACTION_MODE_LATCH ? "BYTE" : "BYTE6");
				codeIndex = ByteCompaction(code, codewords, codeIndex, result);
				break;
			case NUMERIC_COMPACTION_MODE_LATCH:
				Diagnostics::put("NUM");
				codeIndex = NumericCompaction(codewords, codeIndex, result);
				break;
			case ECI_CHARSET:
			case ECI_GENERAL_PURPOSE:
			case ECI_USER_DEFINED: codeIndex = ProcessECI(codewords, codeIndex, codewords[0], code, result); break;
			case BEGIN_MACRO_PDF417_CONTROL_BLOCK:
				Diagnostics::put("MACRO");
				if (macro)
					throw FormatError();
				codeIndex = DecodeMacroBlock(codewords, codeIndex, *customData);
				break;
			case BEGIN_MACRO_PDF417_OPTIONAL_FIELD:
			case MACRO_PDF417_TERMINATOR:
				// Should not see these outside a macro block
				Diagnostics::put("MACROTERMError");
				throw FormatError();
				break;
			case READER_INIT:
				if (codeIndex != 2) { // Must be first codeword after symbol length (ISO/IEC 15438:2015 5.4.1.4)
					Diagnostics::put("RInitError");
					throw FormatError();
				} else {
					readerInit = true;
					Diagnostics::put("RInit");
				}
				break;
			case LINKAGE_EANUCC:
				if (codeIndex != 2) { // Must be first codeword after symbol length (GS1 Composite ISO/IEC 24723:2010 4.3)
					Diagnostics::put("LEANUCCError");
					throw FormatError();
				}
				// TODO: handle else case
				composite = true;
				break;
			case LINKAGE_OTHER:
				// Allowed to treat as invalid by ISO/IEC 24723:2010 5.4.1.5 and 5.4.6.1 when in Basic Channel Mode
				Diagnostics::put("LOtherError");
				throw UnsupportedError("LINKAGE_OTHER, see ISO/IEC 24723:2010 5.4.1.5");
				break;
			// MicroPDF417 function codewords (ISO/IEC 24728:2006 5.4.1.5 and 5.4.1.7)
			case MACRO_05: // case 916: // 05 Macro strings, implied Numeric Compaction latch
			case MACRO_06: // case 917: // 06 Macro strings, implied Text Compaction latch
				if (!microPDF417 || codeIndex != 2 || macro)
					throw FormatError();
				macro = true;
				result.append(code == MACRO_05 ? "[)>\x1e" "05" "\x1d" : "[)>\x1e" "06" "\x1d");
				codeIndex = code == MACRO_05 ? NumericCompaction(codewords, codeIndex, result)
									 : TextCompaction(codewords, codeIndex, result, Mode::MIXED);
				break;
			// case 903: // UCC/EAN-128 emulation, implied Text Compaction latch
			// case 904: // UCC/EAN-128 emulation, implied Numeric Compaction latch
			// case 905: // UCC/EAN-128 emulation with implied 01 AI and 14-digit expansion
			// case 906: // Linked UCC/EAN-128, implied Text Compaction latch
			// case 907: // Linked UCC/EAN-128, implied Numeric Compaction latch
			// case 908: // Code 128 emulation, implied Text Compaction latch
			// case 909: // Code 128 emulation, implied Numeric Compaction latch
			// case 910: // Code 128 standard data package, implied Text Compaction latch
			// case 911: // Code 128 standard data package, implied Numeric Compaction latch
			// case 912: // Linked UCC/EAN-128 with leading date field
			// case 914: // Linked UCC/EAN-128 with implied 10 AI
			// case 915: // Linked UCC/EAN-128 with implied 21 AI
			// case 919: // Reserved
			default:
				if (code >= TEXT_COMPACTION_MODE_LATCH) { // Reserved codewords (all others in switch)
					// Allowed to treat as invalid by ISO/IEC 24723:2010 5.4.6.1 when in Basic Channel Mode
					Diagnostics::put("TEXTError");
					throw UnsupportedError("TEXT_COMPACTION_MODE_LATCH, see ISO/IEC 24723:2010 5.4.6.1");
				} else {
					Diagnostics::put("ASC");
					// Default mode is Text Compaction mode Alpha sub-mode (ISO/IEC 15438:2015 5.4.2.1)
					codeIndex = TextCompaction(codewords, codeIndex - 1, result);
				}
			}
		}
	} catch (std::exception& e) {
		return FormatError(e.what());
	} catch (Error e) {
		return e;
	}

	if (macro)
		result.append("\x1e\x04");

	if (result.empty() && customData->segmentIndex == -1) {
		Diagnostics::put("SEGIDXError");
		return FormatError();
	}

	if (composite) {
		try {
			result.bytes = DecodeComposite(result);
		} catch (std::exception& e) {
			return FormatError(e.what());
		} catch (Error e) {
			return e;
		}
		result.symbology = {'e', '0', 0, AIFlag::GS1};
	}

	StructuredAppendInfo sai;
	if (customData->segmentIndex > -1) {
		sai.count = customData->segmentCount != -1
						? customData->segmentCount
						: (customData->isLastSegment ? customData->segmentIndex + 1 : 0);
		sai.index = customData->segmentIndex;
		sai.id    = customData->fileId;
	}

	return DecoderResult(std::move(result))
		.setStructuredAppend(sai)
		.setReaderInit(readerInit)
		.setCustomData(customData);
}

} // namespace ZXing::Pdf417
