// SPDX-License-Identifier: GPL-2.0-or-later
// Read generated biglybtc-pairing-registration-tests --java-fixtures from stdin.
import java.security.Security;
import java.util.*;
import java.nio.charset.StandardCharsets;
import com.biglybt.core.security.CryptoECCUtils;
import com.biglybt.core.util.*;
import org.gudy.bouncycastle.jce.provider.BouncyCastleProvider;

public final class PairingRegistrationOracle {
    public static void main(String[] args) throws Exception {
        Security.addProvider(new BouncyCastleProvider());
        Scanner scanner = new Scanner(System.in);
        byte[] id = new byte[20];
        Arrays.fill(id, (byte)33);
        for (String operation : List.of("allocate", "update", "disable")) {
            String text = scanner.next();
            byte[] signature = Base32.decode(scanner.next());
            Map<?, ?> request = (Map<?, ?>)BDecoder.decode(Base32.decode(text)).get("req");
            String pk = new String((byte[])request.get("_pk"), StandardCharsets.US_ASCII);
            var key = CryptoECCUtils.rawdataToPubkey(Base32.decode(pk));
            var verifier = CryptoECCUtils.getSignature(key);
            verifier.update(text.getBytes(StandardCharsets.UTF_8));
            if (!verifier.verify(signature)) throw new AssertionError("signature");
            Map<String,Object> expected = new HashMap<>();
            expected.put("_azid", Base32.encode(id));
            expected.put("_pk", pk);
            if (operation.equals("allocate")) {
                expected.put("ac", "");
                expected.put("qr", 1L);
            } else {
                boolean enabled = operation.equals("update");
                expected.put("ac", "OWNED01");
                expected.put("_enabled", enabled ? 1L : 0L);
                expected.put("s", enabled ? List.of(Map.of("sid","xmwebui","port","9091","protocol","HTTP")) : List.of());
            }
            if (!text.equals(Base32.encode(BEncoder.encode(Map.of("req",expected))))) throw new AssertionError("request");
            System.out.println(operation + " Java request and signature OK");
        }
        if (scanner.hasNext()) throw new AssertionError("trailing data");
    }
}
