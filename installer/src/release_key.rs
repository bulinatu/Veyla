// Public half of the Veyla release signing key.
//
// The private key is intentionally not in the repository. Packaging signs
// install-manifest.txt and the setup hash with it; both the installer and the
// application verify with this embedded public key.
pub const RELEASE_MODULUS_HEX: &str = "c34249190a03eed5462ec4c1cbb4ecb0795b175ac21b2d666434687d998c3bd8c029d6ba3068a125ff462d8c097308055c2e9a11fcc7a2e1537055991b5466503004ff00bea6316cd093b29bee3c524aeb34913dbdd9ff01f736790c3d836c2051b6c8b64db3ae8e301a2ebd8e351d3374fd0f3dd367d2b42df86a0bbbfd90f0681d017cbb04ed011e25bfa050201f6620a6deb586b11ff14324ec6ffc6130806f1fd9dfb3c436774202c63b6a3f8654aa6457cf4075535c2edfdc25f2daba4764ab76f4fcc775e86bd0a1cd3c7caff39b35d13e0011e06cdeb1daa8d56e57de11b9842e86b2c5c9bcfbbac66f97e79e57f0ccd8ccb0108badfd085694f7eed059352f4a945881df1848b511f5919b1935402a095b83804feae32bf98c463d37f19d4cb797b22ebf6bc57b68fc9534d3ce54ede114e08a91ca9542e1923465dae40f63721e16638c7cafb6cb54e6eed2d7f4b61aaa557aea12ab46a26dfe19f143065fa4fb6a6b3f57521879f26d7d43362d908eb6cd1a69b97bb4f0962a3ec1";
pub const RELEASE_EXPONENT_HEX: &str = "010001";

pub fn decode_hex(hex: &str) -> Option<Vec<u8>> {
    if hex.len() % 2 != 0 {
        return None;
    }
    let mut out = Vec::with_capacity(hex.len() / 2);
    let bytes = hex.as_bytes();
    let nibble = |b: u8| -> Option<u8> {
        match b {
            b'0'..=b'9' => Some(b - b'0'),
            b'a'..=b'f' => Some(b - b'a' + 10),
            b'A'..=b'F' => Some(b - b'A' + 10),
            _ => None,
        }
    };
    let mut index = 0;
    while index < bytes.len() {
        out.push((nibble(bytes[index])? << 4) | nibble(bytes[index + 1])?);
        index += 2;
    }
    Some(out)
}
