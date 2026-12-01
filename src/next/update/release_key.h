#pragma once

// Public half of the Veyla release signing key. Keep this in sync with
// installer/src/release_key.rs. The private key is not in the repository.
namespace brp::next {

constexpr char kReleaseModulusHex[] =
    "c34249190a03eed5462ec4c1cbb4ecb0795b175ac21b2d666434687d998c3bd8"
    "c029d6ba3068a125ff462d8c097308055c2e9a11fcc7a2e1537055991b546650"
    "3004ff00bea6316cd093b29bee3c524aeb34913dbdd9ff01f736790c3d836c20"
    "51b6c8b64db3ae8e301a2ebd8e351d3374fd0f3dd367d2b42df86a0bbbfd90f"
    "0681d017cbb04ed011e25bfa050201f6620a6deb586b11ff14324ec6ffc6130"
    "806f1fd9dfb3c436774202c63b6a3f8654aa6457cf4075535c2edfdc25f2dab"
    "a4764ab76f4fcc775e86bd0a1cd3c7caff39b35d13e0011e06cdeb1daa8d56e"
    "57de11b9842e86b2c5c9bcfbbac66f97e79e57f0ccd8ccb0108badfd085694f"
    "7eed059352f4a945881df1848b511f5919b1935402a095b83804feae32bf98c"
    "463d37f19d4cb797b22ebf6bc57b68fc9534d3ce54ede114e08a91ca9542e19"
    "23465dae40f63721e16638c7cafb6cb54e6eed2d7f4b61aaa557aea12ab46a"
    "26dfe19f143065fa4fb6a6b3f57521879f26d7d43362d908eb6cd1a69b97bb"
    "4f0962a3ec1";
constexpr char kReleaseExponentHex[] = "010001";

}  // namespace brp::next
