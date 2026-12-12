// SPDX-License-Identifier: GPL-2.0-or-later
import com.biglybt.core.util.Base32;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.Arrays;
import java.util.HexFormat;
import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;
import org.gudy.bouncycastle.crypto.agreement.srp.SRP6Client;
import org.gudy.bouncycastle.crypto.digests.SHA256Digest;

public final class PairingTunnelClient {
    private static byte[] encrypt(SecretKeySpec key, byte[] iv, String json) throws Exception {
        var cipher = Cipher.getInstance("AES/CBC/PKCS5Padding");
        cipher.init(Cipher.ENCRYPT_MODE, key, new IvParameterSpec(iv));
        return cipher.doFinal(json.getBytes(StandardCharsets.UTF_8));
    }

    public static void main(String[] args) throws Exception {
        var random = new SecureRandom();
        var hex = HexFormat.of();
        var client = new SRP6Client();
        client.init(new BigInteger(args[0], 16), BigInteger.valueOf(5), new SHA256Digest(), random);
        var publicClient = client.generateClientCredentials(Base32.decode(args[1]),
                "vuze".getBytes(StandardCharsets.UTF_8), args[4].getBytes(StandardCharsets.UTF_8));
        var secret = client.calculateSecret(new BigInteger(Base32.decode(args[2]))).toByteArray();
        var key = new SecretKeySpec(Arrays.copyOf(secret, 16), "AES");
        var iv = new byte[16];
        random.nextBytes(iv);
        var activation = "{\"url\":\"" + args[3] + "\",\"endpoint\":\"/transmission/rpc\"}";
        System.out.println(Base32.encode(publicClient.toByteArray()));
        System.out.println(Base32.encode(iv));
        System.out.println(Base32.encode(encrypt(key, iv, activation)));
        var calls = new String[]{
            "{\"method\":\"vuze-pairing\",\"arguments\":{\"cmd\":\"status\"}}",
            "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"vuze_pairing\",\"params\":{\"cmd\":\"status\"}}"
        };
        for (var call : calls) {
            random.nextBytes(iv);
            System.out.println(hex.formatHex(iv) + hex.formatHex(encrypt(key, iv, call)));
        }
        System.out.flush();

        var input = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.US_ASCII));
        for (var ignored : calls) {
            var packet = hex.parseHex(input.readLine());
            var cipher = Cipher.getInstance("AES/CBC/PKCS5Padding");
            cipher.init(Cipher.DECRYPT_MODE, key, new IvParameterSpec(packet, 0, 16));
            System.out.println(new String(cipher.doFinal(packet, 16, packet.length - 16), StandardCharsets.UTF_8));
        }
        Arrays.fill(secret, (byte)0);
    }
}
