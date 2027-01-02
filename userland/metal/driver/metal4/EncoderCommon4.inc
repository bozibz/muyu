// SPDX-License-Identifier: BSD-2-Clause-Patent
// What Xcode's tools ask the encoders of Metal 4. Each includes it, as a protocol's methods have to be in the class's own implementation.

- (uint32_t)commandBatchIdOffset { return 0; }
- (BOOL)commandBatchIdRangeMin:(uint32_t *)min max:(uint32_t *)max { return NO; }
- (void)filterCounterRangeWithFirstBatch:(uint32_t)first lastBatch:(uint32_t)last filterIndex:(uint32_t)index {}
- (id)endEncodingAndRetrieveProgramAddressTable {
    [self endEncoding];
    return nil;
}
